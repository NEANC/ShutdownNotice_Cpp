#include "../src/replay.h"

#include <windows.h>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

/** 保留 Release 下的断言，并打印失败行。 */
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

/** 构造按记录号排序的离线系统事件。 */
static EventInfo event(unsigned long id, RecordId record) {
    EventInfo e;
    e.event_id = id;
    e.record_id = record;
    e.file_time = record + 1000;
    e.date = L"2026-12-19 16:28:22";
    return e;
}

/** 只替换外部 System 日志，状态、去重和消息生成均走正式代码。 */
static EventSource source(const std::vector<EventInfo>& log) {
    return {
        [&](RecordId number, EventInfo& value) {
            if (!number && !log.empty()) value = log.back();
            for (const auto& e : log) if (e.record_id == number) value = e;
            return true;
        },
        [&](RecordId after, RecordId through, unsigned long only, std::vector<EventInfo>& out) {
            for (const auto& e : log) {
                if (e.record_id > after && e.record_id <= through && (!only || e.event_id == only))
                    out.push_back(e);
            }
            return true;
        }
    };
}

/** 从文件验证已提交的记录号，避免使用被测代码推导期望值。 */
static RecordId position(const fs::path& path, const wchar_t* key) {
    wchar_t result[32]{};
    GetPrivateProfileStringW(L"LastNotified", key, L"", result, 32, path.c_str());
    return std::wcstoull(result, nullptr, 10);
}

/** 由两个独立进程竞争同一条事件，最终只允许产生一行发送记录。 */
static int compete(const fs::path& directory, unsigned long only) {
    std::vector<EventInfo> log{event(6005, 501)};
    return deliver_pending(directory / "state.ini", source(log), only, 501,
        [&](const std::string&, const std::string&, Delivery) {
            Sleep(150);
            std::ofstream(directory / "sent.txt", std::ios::app) << "sent\n";
            return true;
        }, 0) ? 0 : 1;
}

/** 同时启动开机补发与实时事件处理进程。 */
static bool race(const fs::path& directory, const wchar_t* executable) {
    HANDLE processes[2]{};
    for (int i = 0; i < 2; ++i) {
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION child{};
        auto command = L"\"" + std::wstring(executable) + L"\" \"" + directory.wstring() +
                       L"\" " + (i == 0 ? L"0" : L"6005");
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0,
                            nullptr, nullptr, &startup, &child)) return false;
        CloseHandle(child.hThread);
        processes[i] = child.hProcess;
    }
    bool ok = WaitForMultipleObjects(2, processes, TRUE, 10000) == WAIT_OBJECT_0;
    for (HANDLE child : processes) {
        DWORD code = 1;
        if (!GetExitCodeProcess(child, &code) || code) ok = false;
        CloseHandle(child);
    }
    std::ifstream file(directory / "sent.txt");
    std::string line;
    return ok && std::getline(file, line) && line == "sent" && !std::getline(file, line);
}

/** 回放正常和异常开关机、失败重试、清空日志与并发场景。 */
int wmain(int argc, wchar_t* argv[]) {
    if (argc == 3) return compete(argv[1], std::wcstoul(argv[2], nullptr, 10));
    if (argc == 2 && std::wstring_view(argv[1]) == L"--system") {
        EventInfo latest;
        CHECK(system_events.lookup(0, latest));
        std::vector<EventInfo> events;
        CHECK(system_events.range(0, latest.record_id, 0, events));
        RecordId previous = 0;
        for (const auto& item : events) {
            CHECK(item.record_id > previous && item.record_id <= latest.record_id);
            CHECK(item.event_id == 41 || item.event_id == 6005 ||
                  item.event_id == 6006 || item.event_id == 6008);
            CHECK(item.file_time && !item.date.empty() && !item.desc.empty());
            previous = item.record_id;
        }
        std::printf("System: %zu matching records\n", events.size());
        if (previous) {
            std::vector<EventInfo> single;
            CHECK(system_events.range(previous - 1, previous, events.back().event_id, single));
            CHECK(single.size() == 1 && single.front().record_id == previous);
            CHECK(system_events.lookup(previous, latest) && latest.file_time == single.front().file_time);
        }
        return 0;
    }
    const auto dir = fs::temp_directory_path() / (L"ShutdownNotice 测试 " + std::to_wstring(GetCurrentProcessId()));
    CHECK(fs::create_directory(dir));
    const auto state = dir / "state.ini";
    const RecordId base = 5000000000ULL;
    std::vector<EventInfo> log{event(6005, base)};
    auto reader = source(log);
    std::vector<std::string> sent;
    auto send = [&](const std::string& title, const std::string& text, Delivery mode) {
        sent.push_back(title + " " + text);
        return true;
    };
    CHECK(deliver_pending(state, reader, 0, 0, send, 0));
    CHECK(sent.empty() && position(state, L"6005") == base && position(state, L"41") == base);
    log.push_back(event(6006, base + 1));
    log.push_back(event(6005, base + 2));
    CHECK(deliver_pending(state, reader, 0, 0, send, 0));
    CHECK(sent.size() == 2);
    CHECK(sent[0].find("上次关机") != std::string::npos && sent[0].find("2026-12-19 16:28:22") != std::string::npos);
    CHECK(sent[0].find("上次关机", sent[0].find("6006")) != std::string::npos);
    CHECK(sent[1].find("系统启动完成") == 0 && sent[1].find("6005") != std::string::npos);
    CHECK(deliver_pending(state, reader, 6005, base + 2, send, 0));
    CHECK(deliver_pending(state, reader, 0, 0, send, 0));
    CHECK(sent.size() == 2);

    sent.clear();
    log.push_back(event(41, base + 3));
    log.push_back(event(6008, base + 4));
    log.push_back(event(6005, base + 5));
    CHECK(deliver_pending(state, reader, 41, base + 3, send, 0));
    CHECK(sent.size() == 1 && sent[0].find("41") != std::string::npos);
    CHECK(deliver_pending(state, reader, 0, 0, send, 0));
    CHECK(sent.size() == 3 && sent[1].find("6008") != std::string::npos && sent[2].find("6005") != std::string::npos);

    log.push_back(event(6006, base + 6));
    log.push_back(event(6006, base + 7));
    log.push_back(event(6005, base + 8));
    int failures = 0;
    auto fail_stop = [&](const std::string&, const std::string& text, Delivery delivery) {
        if (text.find("6006") == std::string::npos) return true;
        ++failures;
        return false;
    };
    CHECK(!deliver_pending(state, reader, 6006, base + 7, fail_stop, 0));
    CHECK(failures == 1 && position(state, L"6006") == base + 1);
    CHECK(!deliver_pending(state, reader, 0, 0, fail_stop, 0));
    CHECK(failures == 5 && position(state, L"6006") == base + 1 && position(state, L"6005") == base + 8);
    int attempts = 0;
    CHECK(deliver_pending(state, reader, 0, 0, [&](const auto&, const auto&, Delivery delivery) {
        return delivery == Delivery::Replay && ++attempts >= 3;
    }, 0));
    CHECK(attempts == 4 && position(state, L"6006") == base + 7);

    // 新的实时任务同时送达上一次未确认的关机，只有旧记录标注补发。
    log.push_back(event(6006, base + 9));
    log.push_back(event(6006, base + 10));
    log.back().date = L"2026-12-20 08:15:03";
    sent.clear();
    CHECK(deliver_pending(state, reader, 6006, base + 10, send, 0));
    CHECK(sent.size() == 2);
    CHECK(sent[0].find("上次关机（补发）") == 0 && sent[0].find("2026-12-19 16:28:22") != std::string::npos);
    CHECK(sent[0].find("上次关机", sent[0].find("6006")) != std::string::npos);
    CHECK(sent[1].find("计算机已关闭") == 0 && sent[1].find("2026-12-20 08:15:03") != std::string::npos);
    CHECK(sent[1].find("补发") == std::string::npos && position(state, L"6006") == base + 10);

    log = {event(41, 2), event(6008, 3), event(6005, 4)};
    sent.clear();
    CHECK(deliver_pending(state, reader, 0, 0, send, 0));
    CHECK(sent.size() == 3 && position(state, L"41") == 2 && position(state, L"6005") == 4);
    log = {event(41, 1), event(6008, 4), event(6005, 500)};
    log[1].file_time += 5000;
    sent.clear();
    CHECK(deliver_pending(state, reader, 0, 0, send, 0));
    CHECK(sent.size() == 3 && position(state, L"41") == 1);
    CHECK(race(dir, argv[0]));
    CHECK(position(state, L"6005") == 501);

    // 模拟状态可读但禁止替换。渠道已确认，不能在本轮重复推送。
    log.push_back(event(6005, 502));
    sent.clear();
    HANDLE blocked = CreateFileW(state.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(blocked != INVALID_HANDLE_VALUE);
    CHECK(!deliver_pending(state, reader, 0, 0, send, 0));
    CloseHandle(blocked);
    CHECK(sent.size() == 1 && position(state, L"6005") == 501);
    CHECK(!fs::exists(dir / "state.ini.tmp"));
    fs::remove_all(dir);
}
