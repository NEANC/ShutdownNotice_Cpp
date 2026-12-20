#include "replay.h"

#include <windows.h>
#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace {
namespace fs = std::filesystem;

struct Progress {
    std::map<unsigned long, RecordId> ids{{41, 0}, {6005, 0}, {6006, 0}, {6008, 0}};
    RecordId time = 0;  // 最大记录号的 UTC 时间，区分清空前后的同号记录

    /** 返回已确认的最大记录号。 */
    RecordId highest() const {
        RecordId high = 0;
        for (auto entry : ids) high = std::max(high, entry.second);
        return high;
    }

    /** 只接受四个完整的进度值，损坏的状态不能被误当成首次安装。 */
    bool load(const fs::path& path) {
        std::ifstream file(path);
        std::set<unsigned long> seen;
        std::string line, section;
        while (std::getline(file, line)) {
            std::istringstream row(line);
            row >> std::ws;
            if (row.eof() || row.peek() == '#' || row.peek() == ';') continue;
            if (row.peek() == '[') {
                row >> section;
                continue;
            }
            if (section == "[LastNotified]") {
                unsigned long id;
                char eq;
                RecordId value;
                if (!(row >> id >> eq >> std::ws) || eq != '=' || row.peek() == '-' ||
                    !(row >> value) || !(row >> std::ws).eof()) return false;
                if (ids.count(id)) {
                    ids[id] = value;
                    seen.insert(id);
                }
            } else if (section == "[System]" && line.rfind("Time=", 0) == 0) {
                if (!(std::istringstream(line.substr(5)) >> time)) return false;
            }
        }
        return !file.bad() && seen.size() == ids.size();
    }

    /** 写完同目录的临时文件再替换，保留发生故障前的完整进度。 */
    bool save(const fs::path& path) const {
        auto temp = path;
        temp += L".tmp";
        std::ofstream file(temp, std::ios::trunc);
        file << "[LastNotified]\n";
        for (auto [id, record] : ids) file << id << " = " << record << '\n';
        file << "\n[System]\nTime=" << time << '\n';
        file.close();
        if (file && MoveFileExW(temp.c_str(), path.c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        DeleteFileW(temp.c_str());
        return false;
    }
};

/** 锁定安装目录，不能直接锁住将被原子替换的 state.ini。 */
class StateLock {
    HANDLE mutex = nullptr;
public:
    /** 所有会话使用相同目录名，包括 S4U 和交互式进程。 */
    explicit StateLock(const fs::path& path) {
        auto name = path.generic_wstring();
        CharUpperBuffW(name.data(), static_cast<DWORD>(name.size()));
        mutex = CreateMutexW(nullptr, FALSE, (L"Global\\ShutdownNotice." + name).c_str());
        if (mutex && WaitForSingleObject(mutex, INFINITE) == WAIT_FAILED) {
            CloseHandle(mutex);
            mutex = nullptr;
        }
    }

    /** 退出当前轮次后立即允许其他进程处理，重试间隔内不占用锁。 */
    ~StateLock() {
        if (mutex) {
            ReleaseMutex(mutex);
            CloseHandle(mutex);
        }
    }

    /** 检查锁是否获取成功。 */
    explicit operator bool() const { return mutex != nullptr; }
};

enum class BatchResult { Complete, Retry, Failed };

/** 一轮内按记录号处理，只有当前事件类型需要等待更早的失败记录。 */
BatchResult deliver_batch(const fs::path& path, const EventSource& source, unsigned long only,
                          RecordId through, const Notify& send) {
    StateLock lock(path);
    EventInfo latest;
    if (!lock || !source.lookup(0, latest) || through > latest.record_id) return BatchResult::Failed;
    Progress state;
    if (!fs::exists(path)) {
        const RecordId base = only && through ? through - 1 : latest.record_id;
        for (auto& entry : state.ids) entry.second = base;
        if (base == latest.record_id) state.time = latest.file_time;
        if (!state.save(path)) return BatchResult::Failed;
    } else {
        if (!state.load(path)) return BatchResult::Failed;
        const RecordId high = state.highest();
        EventInfo previous;
        if (high && high <= latest.record_id && state.time && !source.lookup(high, previous))
            return BatchResult::Failed;
        if (high > latest.record_id || (previous.record_id && previous.file_time != state.time)) {
            state = Progress{};
            if (!state.save(path)) return BatchResult::Failed;
        }
    }

    const auto limit = through ? through : latest.record_id;
    RecordId after = limit;
    for (auto [id, record] : state.ids) {
        if (!only || only == id) after = std::min(after, record);
    }
    if (after >= limit) return BatchResult::Complete;
    std::vector<EventInfo> pending;
    if (!source.range(after, limit, only, pending)) return BatchResult::Failed;

    std::set<unsigned long> failed;
    for (const auto& event : pending) {
        const auto id = event.event_id;
        auto& position = state.ids.at(id);
        if (event.record_id <= position || failed.count(id)) continue;
        const bool previous_shutdown = id == 6006 && (!only || event.record_id < through);
        const char* title = nullptr;
        switch (id) {
            case 41:   title = "计算机在意外关闭的情况下自动重启"; break;
            case 6005: title = "系统启动完成"; break;
            case 6006: title = previous_shutdown ? "上次关机（补发）" : "计算机已关闭"; break;
            case 6008: title = "计算机意外关闭"; break;
        }
        auto body = event_message(event);
        if (previous_shutdown) body += "（上次关机补发）";
        if (!send(title, body, only ? Delivery::Event : Delivery::Replay)) {
            failed.insert(id);
            continue;
        }
        if (event.record_id > state.highest()) state.time = event.file_time;
        position = event.record_id;
        // 渠道已确认但持久化失败时停止，避免本次执行内再次发送同一条。
        if (!state.save(path)) return BatchResult::Failed;
    }
    return failed.empty() ? BatchResult::Complete : BatchResult::Retry;
}
} // namespace

/** 实时投递一次，开机补发失败时重读进度再试，最多额外三次。 */
bool deliver_pending(const std::filesystem::path& path, const EventSource& source,
                     unsigned long only, RecordId through, const Notify& send,
                     unsigned long retry_delay_ms) {
    for (int attempt = 0; ; ++attempt) {
        const auto result = deliver_batch(path, source, only, through, send);
        if (result == BatchResult::Complete) return true;
        if (result == BatchResult::Failed || only || attempt == 3) return false;
        Sleep(retry_delay_ms);
    }
}
