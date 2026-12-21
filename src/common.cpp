#include "common.h"
#include "notify.h"
#include "replay.h"

#include <windows.h>
#include <winevt.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <winrt/Windows.Data.Json.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <sstream>
#include <vector>

#pragma comment(lib, "wevtapi.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")

// SDK 兼容: WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 需要 Win8 SDK+
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 0x00000800
#endif

// Release 构建: 不执行控制台输出，不执行计时统计
// dbg 诊断版本定义 SN_DEBUG_TIMING，保留输出和耗时记录
#if !defined(NDEBUG) || defined(SN_DEBUG_TIMING)
#define DEBUG_FPRINTF std::fprintf
#else
#define DEBUG_FPRINTF(...) ((void)0)
#endif


// 硬编码参数
static constexpr const wchar_t* EVENT_CHANNEL = L"System";            ///< 事件日志通道
static constexpr const wchar_t* SERVER_HOST = L"sctapi.ftqq.com";     ///< Server酱 API 主机
static constexpr const wchar_t* CONFIG_FILE = L"config.ini";          ///< 配置文件名
static constexpr unsigned long HTTP_RESOLVE_TIMEOUT_MS = 300;         ///< DNS 解析超时
static constexpr unsigned long HTTP_CONNECT_TIMEOUT_MS = 500;         ///< 连接超时
static constexpr unsigned long HTTP_SEND_TIMEOUT_MS = 500;            ///< 发送超时
static constexpr unsigned long HTTP_RECEIVE_TIMEOUT_MS = 800;         ///< 接收超时

// 耗时统计（仅在 define SN_DEBUG_TIMING 时启用）
#ifdef SN_DEBUG_TIMING
class ScopeTimer {
public:
    explicit ScopeTimer(const char* name) : name_(name) {
        QueryPerformanceFrequency(&freq_);
        QueryPerformanceCounter(&start_);
    }
    ~ScopeTimer() {
        LARGE_INTEGER end;
        QueryPerformanceCounter(&end);
        double ms = 1000.0 * static_cast<double>(end.QuadPart - start_.QuadPart)
                  / static_cast<double>(freq_.QuadPart);
        wchar_t buf[128];
        int len = swprintf_s(buf, L"[耗时] %hs: %.3f ms\n", name_, ms);
        if (len > 0) {
            DWORD written = 0;
            WriteConsoleW(GetStdHandle(STD_ERROR_HANDLE), buf,
                          static_cast<DWORD>(len), &written, nullptr);
        }
    }
private:
    const char* name_;
    LARGE_INTEGER freq_{};
    LARGE_INTEGER start_{};
};
#define SN_TIMER(name) ScopeTimer timer_##__LINE__(name)
#else
#define SN_TIMER(name) ((void)0)
#endif

/** 初始化调试控制台为 UTF-8 编码，确保 printf 中文正常显示 */
void init_debug_console_utf8() {
#ifdef SN_DEBUG_TIMING
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
}

/** 诊断版本等待用户按键。使用 WriteConsoleW 避免中文乱码 */
void debug_wait_if_enabled() {
#ifdef SN_DEBUG_TIMING
    // 首次调用时设置控制台 UTF-8 代码页，确保 printf 中文正常显示
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    const wchar_t msg[] = L"\n[结束] 按 Enter 键退出...";
    DWORD written = 0;
    WriteConsoleW(GetStdHandle(STD_ERROR_HANDLE), msg,
                  static_cast<DWORD>(wcslen(msg)), &written, nullptr);
    std::getchar();
#endif
}


// 配置缓存
struct ConfigCache {
    // [serverchan]
    std::string serverchan_sendkey;
    // [dingtalk]
    std::string dingtalk_access_token;
    std::string dingtalk_secret;
    // [notify]
    std::string notify_mode = "failover";            ///< primary_only | failover | both_sequential
    std::string notify_primary = "dingtalk";       ///< dingtalk | serverchan
    // [http]
    std::string ack_mode = "response_header";        ///< response_header | send_completed

    bool loaded = false;
};
static ConfigCache g_config;


/** 去除字符串首尾空白字符 */
static std::string trim(std::string_view s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) return {};
    auto end = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(start, end - start + 1));
}


/** 配置文件模板内容 */
static constexpr const char* CONFIG_TEMPLATE =
    "# 关机通知系统 - 配置文件\n"
    "# 支持同时配置多个通知渠道，任一渠道成功即视为推送成功\n"
    "\n"
    "[notify]\n"
    "# 通知策略: primary_only (仅主通道) / failover (主通道失败后备用) / both_sequential (串行双通道)\n"
    "mode = failover\n"
    "# 主通道: dingtalk / serverchan\n"
    "primary = dingtalk\n"
    "\n"
    "[serverchan]\n"
    "# ServerChan 推送密钥\n"
    "sendkey = \n"
    "\n"
    "[dingtalk]\n"
    "# 钉钉机器人密钥\n"
    "access_token = \n"
    "\n"
    "# 钉钉机器人加签密钥 (可选)，留空则不启用加签\n"
    "secret = \n"
    "\n"
    "[http]\n"
    "# 确认模式: response_header (等待服务器返回状态码) / send_completed (发送后立即终止程序，不保证信息送达)\n"
    "ack_mode = response_header\n";


/** 钉钉 Webhook 基础 URL */
static constexpr const char* DINGTALK_BASE_URL =
    "https://oapi.dingtalk.com/robot/send?access_token=";


/** 定位共享配置和事件状态所在的程序目录。 */
static std::filesystem::path program_directory() {
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!len || len >= MAX_PATH) throw std::runtime_error("Invalid executable path");
    return std::filesystem::path(path).parent_path();
}

/** 从程序所在目录加载配置，避免计划任务工作目录不同而读取错误文件。 */
static void load_config() {
    if (g_config.loaded) return;
    g_config.loaded = true;
    auto config_path = program_directory() / CONFIG_FILE;
    std::ifstream file(config_path);
    if (!file.is_open()) {
        std::ofstream out(config_path);
        if (out.is_open()) {
            out << CONFIG_TEMPLATE;
            out.close();
            DEBUG_FPRINTF(stderr, "[配置] 已生成模板配置文件 config.ini，请填写后重新运行\n");
        } else {
            DEBUG_FPRINTF(stderr, "[错误] 无法创建配置文件 config.ini\n");
        }
        std::exit(1);
    }

    std::string line;
    std::string section;
    while (std::getline(file, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;

        if (line[0] == '[' && line.back() == ']') {
            section = line;
            continue;
        }

        auto eq = line.find('=');
        if (eq == std::string::npos) continue;

        auto key = trim(std::string_view(line.data(), eq));
        auto val = trim(std::string_view(line.data() + eq + 1,
                                          line.size() - eq - 1));

        if (section == "[serverchan]" && key == "sendkey")
            g_config.serverchan_sendkey = val;
        else if (section == "[dingtalk]") {
            if (key == "access_token" && !val.empty()) {
                g_config.dingtalk_access_token = val;
            } else if (key == "secret")
                g_config.dingtalk_secret = val;
        } else if (section == "[notify]") {
            if (key == "mode")  g_config.notify_mode = val;
            else if (key == "primary") g_config.notify_primary = val;
        } else if (section == "[http]") {
            if (key == "ack_mode")  g_config.ack_mode = val;
        }
    }
}


/** 获取 SendKey：优先从缓存读取，其次从环境变量 SC_SENDKEY */
static const std::string& get_sendkey() {
    load_config();
    if (!g_config.serverchan_sendkey.empty())
        return g_config.serverchan_sendkey;

    static const char* env_key = std::getenv("SC_SENDKEY");
    static std::string env_val = env_key ? env_key : "";
    return env_val;
}


// 辅助函数

/** 将宽字符串转换为 UTF-8 编码字符串 */
std::string wide_to_utf8(std::wstring_view wstr) {
    if (wstr.empty()) return {};

    int size_needed = WideCharToMultiByte(
        CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()),
        nullptr, 0, nullptr, nullptr);
    if (size_needed <= 0) return {};

    std::string result(size_needed, '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wstr.data(), static_cast<int>(wstr.size()),
        result.data(), size_needed, nullptr, nullptr);
    return result;
}


/** HMAC-SHA256，返回 Base64 编码结果。SHA-256 输出固定 32 字节，无需查询 */
static std::string hmac_sha256_base64(const std::string& key,
                                      const std::string& data) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;

    NTSTATUS status = BCryptOpenAlgorithmProvider(
        &hAlg, BCRYPT_SHA256_ALGORITHM, nullptr,
        BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (!BCRYPT_SUCCESS(status)) return {};

    status = BCryptCreateHash(
        hAlg, &hHash, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
        static_cast<ULONG>(key.size()), 0);
    if (!BCRYPT_SUCCESS(status)) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return {};
    }

    status = BCryptHashData(
        hHash,
        reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
        static_cast<ULONG>(data.size()), 0);

    // SHA-256 固定 32 字节，省去 BCryptGetProperty 查询
    std::array<BYTE, 32> hash{};
    status = BCryptFinishHash(hHash, hash.data(), static_cast<ULONG>(hash.size()), 0);

    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);

    if (!BCRYPT_SUCCESS(status)) return {};

    DWORD base64_size = 0;
    CryptBinaryToStringA(hash.data(), static_cast<DWORD>(hash.size()),
                         CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                         nullptr, &base64_size);
    if (base64_size == 0) return {};

    std::string result(base64_size, '\0');
    CryptBinaryToStringA(hash.data(), static_cast<DWORD>(hash.size()),
                         CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                         result.data(), &base64_size);
    while (!result.empty() && result.back() == '\0') result.pop_back();
    return result;
}


/** URL 编码（保留字母数字和 -_.~） */
static std::string url_encode(const std::string& s) {
    std::string result;
    result.reserve(s.size() * 3);
    char buf[4];

    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            result += static_cast<char>(c);
        } else {
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            result += buf;
        }
    }
    return result;
}


/** JSON 字符串转义 — 直接追加到目标 buffer（避免临时 std::string） */
static void append_json_escaped(std::string& out, std::string_view s) {
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04X",
                                  static_cast<unsigned char>(c));
                    out += buf;
                } else {
                    out += c;
                }
                break;
        }
    }
}


/** 只接受顶层数值为零的业务结果，拒绝空响应、类型错误和嵌套的同名字段。 */
bool response_accepted(unsigned long status, std::string_view body, const wchar_t* field) {
    if (status < 200 || status >= 300) return false;
    if (!field) return true;
    Microsoft::WRL::Wrappers::RoInitializeWrapper apartment(RO_INIT_MULTITHREADED);
    if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) return false;
    try {
        using namespace winrt::Windows::Data::Json;
        // 工厂和当前 COM 单元同寿命，避免在下一条回执中复用失效的缓存。
        auto parser = winrt::try_get_activation_factory<JsonObject, IJsonObjectStatics>();
        return parser && parser.Parse(winrt::to_hstring(body)).GetNamedNumber(field) == 0;
    } catch (const winrt::hresult_error&) {
        return false;
    }
}

/** 通用 HTTP POST JSON 请求。 */
static bool http_post_json(const std::wstring& host, WORD port,
                           const std::wstring& path, bool use_ssl,
                           const std::string& json_body, Delivery delivery,
                           const wchar_t* result_field) {
    SN_TIMER("http.total");

    HINTERNET hSession = nullptr;
    {
        SN_TIMER("http.WinHttpOpen");
        hSession = WinHttpOpen(
            L"ShutdownNotice/1.0",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!hSession) return false;

    HINTERNET hConnect = nullptr;
    {
        SN_TIMER("http.WinHttpConnect");
        hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    }
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD flags = use_ssl ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = nullptr;
    {
        SN_TIMER("http.WinHttpOpenRequest");
        hRequest = WinHttpOpenRequest(
            hConnect, L"POST", path.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    }
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    if (delivery == Delivery::Replay) {
        WinHttpSetTimeouts(hRequest, 5000, 5000, 5000, 5000);
    } else {
        WinHttpSetTimeouts(hRequest, HTTP_RESOLVE_TIMEOUT_MS, HTTP_CONNECT_TIMEOUT_MS,
                           HTTP_SEND_TIMEOUT_MS, HTTP_RECEIVE_TIMEOUT_MS);
    }

    // 强制 TLS 1.2: oapi.dingtalk.com 要求 TLS 1.2+
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_SECURE_PROTOCOLS,
                     &protocols, sizeof(protocols));

    const wchar_t* headers = L"Content-Type: application/json; charset=utf-8\r\n";
    DWORD header_len = static_cast<DWORD>(wcslen(headers));

    BOOL ok = FALSE;
    {
        SN_TIMER("http.WinHttpSendRequest");
        ok = WinHttpSendRequest(
            hRequest, headers, header_len,
            const_cast<char*>(json_body.data()),
            static_cast<DWORD>(json_body.size()),
            static_cast<DWORD>(json_body.size()), 0);
    }

    if (!ok) {
        DEBUG_FPRINTF(stderr, "[错误] HTTP 请求失败: %lu\n", GetLastError());
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    // 极速模式: 发送完成即返回，不等待服务器响应
    load_config();
    if (delivery == Delivery::Configured && g_config.ack_mode == "send_completed") {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return true;
    }

    {
        SN_TIMER("http.WinHttpReceiveResponse");
        ok = WinHttpReceiveResponse(hRequest, nullptr);
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    if (ok) {
        ok = WinHttpQueryHeaders(
            hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status_code, &status_size, WINHTTP_NO_HEADER_INDEX);
    }

    std::string body;
    if (ok && delivery != Delivery::Configured && status_code >= 200 && status_code < 300) {
        char buffer[4096];
        DWORD bytes = 0;
        do {
            ok = WinHttpReadData(hRequest, buffer, sizeof(buffer), &bytes);
            if (!ok || body.size() + bytes > 65536) {
                ok = FALSE;
                break;
            }
            body.append(buffer, bytes);
        } while (bytes);
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (!ok) {
        DEBUG_FPRINTF(stderr, "[错误] 未收到服务器响应\n");
        return false;
    }

    if (!response_accepted(status_code, body, delivery == Delivery::Configured ? nullptr : result_field)) {
        DEBUG_FPRINTF(stderr, "[错误] 推送未获确认，HTTP %lu\n", status_code);
        return false;
    }

    return true;
}


// 事件日志查询

using EventHandle = std::unique_ptr<void, decltype(&EvtClose)>;

/** 仅 1074 需要从发布者的消息资源中提取关机原因。 */
static std::wstring event_description(EVT_HANDLE event, unsigned long id, const wchar_t* provider) {
    switch (id) {
        case 41:   return L"系统未正常关机即重启";
        case 6005: return L"事件日志服务已启动";
        case 6006: return L"事件日志服务已停止";
        case 6008: return L"上一次系统关闭是意外的";
        case 1074: break;
        default:   return {};
    }
    EventHandle publisher(provider ? EvtOpenPublisherMetadata(nullptr, provider, nullptr, 0, 0)
                                   : nullptr, EvtClose);
    DWORD size = 0;
    EvtFormatMessage(publisher.get(), event, 0, 0, nullptr, EvtFormatMessageEvent, 0, nullptr, &size);
    if (!size) return {};
    std::wstring result(size, L'\0');
    if (!EvtFormatMessage(publisher.get(), event, 0, 0, nullptr, EvtFormatMessageEvent,
                          size, result.data(), &size)) return {};
    while (!result.empty() && (result.back() == L'\0' || result.back() == L'\n' || result.back() == L'\r'))
        result.pop_back();
    return result;
}

/** 使用系统属性的原始类型，记录号与 UTC 时间均保留完整 64 位。 */
static bool render_event(EVT_HANDLE context, EVT_HANDLE event, EventInfo& info, bool describe) {
    DWORD size = 0, count = 0;
    if (!EvtRender(context, event, EvtRenderEventValues, 0, nullptr, &size, &count) &&
        GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
    std::vector<BYTE> buffer(size);
    if (!EvtRender(context, event, EvtRenderEventValues, size, buffer.data(), &size, &count)
        || count < EvtSystemPropertyIdEND) return false;
    const auto values = reinterpret_cast<const EVT_VARIANT*>(buffer.data());
    if (values[EvtSystemEventRecordId].Type != EvtVarTypeUInt64 ||
        values[EvtSystemTimeCreated].Type != EvtVarTypeFileTime) return false;
    info.event_id = values[EvtSystemEventID].UInt16Val;
    info.record_id = values[EvtSystemEventRecordId].UInt64Val;
    info.file_time = values[EvtSystemTimeCreated].FileTimeVal;
    if (!describe) return true;

    FILETIME ft{static_cast<DWORD>(info.file_time), static_cast<DWORD>(info.file_time >> 32)};
    SYSTEMTIME utc{}, local{};
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
        return false;
    wchar_t date[32];
    swprintf_s(date, L"%04u-%02u-%02u %02u:%02u:%02u", local.wYear, local.wMonth,
               local.wDay, local.wHour, local.wMinute, local.wSecond);
    info.date = date;
    if (values[EvtSystemComputer].Type == EvtVarTypeString)
        info.computer = values[EvtSystemComputer].StringVal;
    info.desc = event_description(event, info.event_id, values[EvtSystemProviderName].StringVal);
    return true;
}

/** 倒序查询只取一条，正序读取整个区间。区分查询失败和正常读完。 */
static bool read_system(const std::wstring& xpath, bool latest, bool describe,
                        std::vector<EventInfo>& result) {
    DWORD direction = latest ? EvtQueryReverseDirection : EvtQueryForwardDirection;
    EventHandle query(EvtQuery(nullptr, EVENT_CHANNEL, xpath.c_str(),
                               EvtQueryChannelPath | direction), EvtClose);
    EventHandle context(EvtCreateRenderContext(0, nullptr, EvtRenderContextSystem), EvtClose);
    if (!query || !context) return false;
    for (;;) {
        EVT_HANDLE raw = nullptr;
        DWORD returned = 0;
        if (!EvtNext(query.get(), 1, &raw, INFINITE, 0, &returned))
            return GetLastError() == ERROR_NO_MORE_ITEMS;
        EventHandle event(raw, EvtClose);
        if (!render_event(context.get(), event.get(), result.emplace_back(), describe)) return false;
        if (latest) return true;
    }
}

/** 查询最新记录或核对旧记录的时间，不做消息格式化。 */
static bool lookup_record(RecordId record, EventInfo& info) {
    std::vector<EventInfo> records;
    const std::wstring xpath = record ? L"*[System[EventRecordID=" + std::to_wstring(record) + L"]]" : L"*";
    if (!read_system(xpath, true, false, records)) return false;
    info = records.empty() ? EventInfo{} : std::move(records.front());
    return true;
}

/** 限定日志来源，避免其他发布者使用同一事件编号时误报。 */
static std::wstring provider_filter(unsigned long id) {
    if (id == 41) return L"Provider[@Name='Microsoft-Windows-Kernel-Power'] and EventID=41";
    if (id == 1074) return L"EventID=1074";
    if (id) return L"Provider[@Name='EventLog'] and EventID=" + std::to_wstring(id);
    return L"(Provider[@Name='Microsoft-Windows-Kernel-Power'] and EventID=41) or "
           L"(Provider[@Name='EventLog'] and (EventID=6005 or EventID=6006 or EventID=6008))";
}

/** 在一次固定的日志快照中按记录号正序读取待推送事件。 */
static bool read_range(RecordId after, RecordId through, unsigned long only,
                       std::vector<EventInfo>& result) {
    auto xpath = L"*[System[EventRecordID > " + std::to_wstring(after) +
                 L" and EventRecordID <= " + std::to_wstring(through) +
                 L" and (" + provider_filter(only) + L")]]";
    return read_system(xpath, false, true, result);
}

const EventSource system_events{lookup_record, read_range};

/** 无记录号时查询该类型最新一条事件。 */
bool query_latest_event(unsigned long event_id, EventInfo& info) {
    SN_TIMER("query_latest_event");
    std::vector<EventInfo> records;
    if (!read_system(L"*[System[" + provider_filter(event_id) + L"]]", true, true, records)
        || records.empty()) return false;
    info = std::move(records.front());
    return true;
}

/** 按任务记录编号获取原始关机原因，避免短时间内多个 1074 混淆。 */
static bool query_shutdown(RecordId record, EventInfo& info) {
    if (!record) return query_latest_event(1074, info);
    std::vector<EventInfo> records;
    if (!read_system(L"*[System[EventID=1074 and EventRecordID=" + std::to_wstring(record) + L"]]",
                     true, true, records) || records.empty()) return false;
    info = std::move(records.front());
    return true;
}


// 通知接口实现

/** 发送 Server酱 消息，受跟踪事件检查 code。 */
bool send_serverchan_notify(const std::string& title,
                            const std::string& desp, Delivery delivery) {
    const auto& sendkey = get_sendkey();
    if (sendkey.empty()) {
        DEBUG_FPRINTF(stderr, "[ServerChan] 未配置 sendkey, 跳过\n");
        return false;
    }

    std::string json_body;
    json_body.reserve(64 + title.size() + desp.size() + desp.size() / 8);
    json_body = "{\"title\":\"";
    append_json_escaped(json_body, title);
    json_body += "\",\"desp\":\"";
    append_json_escaped(json_body, desp);
    json_body += "\"}";

    std::wstring wsendkey(sendkey.begin(), sendkey.end());
    std::wstring path = L"/" + wsendkey + L".send";

    return http_post_json(SERVER_HOST, INTERNET_DEFAULT_HTTPS_PORT,
                          path, true, json_body, delivery, L"code");
}


/** 发送钉钉机器人消息，受跟踪事件检查 errcode。 */
bool send_dingtalk_notify(const std::string& title,
                          const std::string& desp, Delivery delivery) {
    load_config();
    const auto& access_token = g_config.dingtalk_access_token;
    if (access_token.empty()) {
        DEBUG_FPRINTF(stderr, "[钉钉] 未配置 access_token, 跳过\n");
        return false;
    }

    // 拼接完整 URL: https://oapi.dingtalk.com/robot/send?access_token=xxx
    std::string full_url = DINGTALK_BASE_URL + access_token;
    std::string_view url_view = full_url;

    // 解析 https:// 前缀
    url_view = url_view.substr(8);  // skip "https://"

    auto slash_pos = url_view.find('/');
    std::string host, path;
    if (slash_pos != std::string_view::npos) {
        host = url_view.substr(0, slash_pos);
        path = url_view.substr(slash_pos);
    } else {
        host = url_view;
        path = "/";
    }

    const auto& secret = g_config.dingtalk_secret;
    if (!secret.empty()) {
        auto now = std::chrono::system_clock::now();
        auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()).count();
        std::string timestamp = std::to_string(ts);

        std::string sign_raw;
        sign_raw.reserve(timestamp.size() + 1 + secret.size());
        sign_raw = timestamp;
        sign_raw += '\n';
        sign_raw += secret;

        std::string sign = hmac_sha256_base64(secret, sign_raw);
        std::string sep = (path.find('?') == std::string::npos) ? "?" : "&";
        path += sep;
        path += "timestamp=";
        path += timestamp;
        path += "&sign=";
        path += url_encode(sign);
    }

    std::string json_body;
    json_body.reserve(128 + title.size() + desp.size() + desp.size() / 8);
    json_body = "{\"msgtype\":\"markdown\",\"markdown\":{\"title\":\"";
    append_json_escaped(json_body, title);
    json_body += "\",\"text\":\"";
    append_json_escaped(json_body, desp);
    json_body += "\"}}";

    std::wstring whost(host.begin(), host.end());
    std::wstring wpath(path.begin(), path.end());

    return http_post_json(whost, INTERNET_DEFAULT_HTTPS_PORT,
                          wpath, true, json_body, delivery, L"errcode");
}


/** 统一返回所选策略的发送结果，供退出码与事件进度共用。 */
bool send_notify(const std::string& title, const std::string& desp, Delivery delivery) {
    SN_TIMER("send_notify");
    load_config();
    return notify_channels(g_config.notify_mode, g_config.notify_primary,
        [&] { return send_serverchan_notify(title, desp, delivery); },
        [&] { return send_dingtalk_notify(title, desp, delivery); });
}


/** 实时推送与补发使用相同事件格式，时间取自系统日志。 */
std::string event_message(const EventInfo& event) {
    return "**事件ID: " + std::to_string(event.event_id) +
           "**  \n\n**时间**: " + wide_to_utf8(event.date) +
           "  \n\n**详情**: " + wide_to_utf8(event.desc);
}

// 命令行解析 & process_event_notify

/** 解析 ISO-8601 UTC 时间字符串并转为本地时间 */
static std::wstring local_time_from_iso_utc(std::wstring_view iso) {
    // 输入如 "2026-06-08T12:30:45.000000000Z" 或 "2026-06-08T12:30:45"
    if (iso.size() < 19) return std::wstring(iso);

    SYSTEMTIME utc{};
    std::wstring s(iso.substr(0, 19));  // "YYYY-MM-DDTHH:MM:SS"
    s[10] = L' ';  // T → 空格，用于 swscanf
    if (swscanf_s(s.c_str(), L"%hu-%hu-%hu %hu:%hu:%hu",
                  &utc.wYear, &utc.wMonth, &utc.wDay,
                  &utc.wHour, &utc.wMinute, &utc.wSecond) != 6) {
        return std::wstring(iso);
    }

    SYSTEMTIME local{};
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        return std::wstring(iso);
    }

    wchar_t buf[32];
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u",
               local.wYear, local.wMonth, local.wDay,
               local.wHour, local.wMinute, local.wSecond);
    return buf;
}


/** 检测 Task Scheduler 变量未被替换 (形如 $(xxx)) */
static bool is_unresolved_task_var(std::wstring_view v) {
    return v.size() >= 3 && v[0] == L'$' && v[1] == L'(';
}

/** 综合检查 EventArgs 是否可用作 fast path */
static bool is_usable_event_args(unsigned long expected_event_id,
                                 const EventArgs& args) {
    if (!args.valid) return false;
    if (args.event_id != expected_event_id) return false;
    if (args.system_time.empty()) return false;
    if (is_unresolved_task_var(args.system_time)) return false;
    if (!args.computer.empty() && is_unresolved_task_var(args.computer)) return false;
    return true;
}


bool parse_event_args(int argc, wchar_t* argv[], EventArgs& out) {
    out.valid = false;
    bool has_any = false;

    for (int i = 1; i < argc; ++i) {
        std::wstring_view arg(argv[i]);

        if (arg == L"--event-id" && i + 1 < argc) {
            out.event_id = wcstoul(argv[++i], nullptr, 10);
            has_any = true;
        } else if (arg == L"--time" && i + 1 < argc) {
            out.system_time = local_time_from_iso_utc(argv[++i]);
            has_any = true;
        } else if (arg == L"--computer" && i + 1 < argc) {
            out.computer = argv[++i];
            has_any = true;
        } else if (arg == L"--provider" && i + 1 < argc) {
            out.provider = argv[++i];
            has_any = true;
        } else if (arg == L"--record" && i + 1 < argc) {
            out.record_id = _wcstoui64(argv[++i], nullptr, 10);
            has_any = true;
        }
    }

    out.valid = has_any;
    return has_any;
}


/** 1074 不进入状态锁或重试流程，其他实时任务只推进至触发记录。 */
int process_event_notify(unsigned long event_id, const EventArgs* args) {
    SN_TIMER("process_event_notify");
    try {
        RecordId record = args && is_usable_event_args(event_id, *args) ? args->record_id : 0;
        EventInfo info;
        if (event_id == 1074) {
            if (!query_shutdown(record, info)) return 1;
            return send_notify("计算机正在关闭", event_message(info)) ? 0 : 1;
        }
        if (!record) {
            if (!query_latest_event(event_id, info)) return 1;
            record = info.record_id;
        }
        return deliver_pending(program_directory() / L"state.ini", system_events,
                               event_id, record, send_notify) ? 0 : 1;
    } catch (...) {
        return 1;
    }
}

/** 只在 --replay 模式下补发，不另外发送独立开机消息。 */
int replay_events() {
    return deliver_pending(program_directory() / L"state.ini", system_events,
                           0, 0, send_notify) ? 0 : 1;
}
