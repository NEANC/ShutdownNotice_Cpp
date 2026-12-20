#pragma once

#include <string>
#include <string_view>


// 关机通知系统 - 共享声明
// 功能：查询 Windows 事件日志，格式化后通过 Server酱/钉钉 推送通知

/** 事件日志查询结果 */
struct EventInfo {
    std::wstring date;      ///< 事件发生时间
    std::wstring computer;  ///< 计算机名称
    std::wstring desc;      ///< 事件详细描述
    unsigned long event_id = 0;
    unsigned long long record_id = 0;
    unsigned long long file_time = 0;  ///< UTC FILETIME，用于识别日志清空后复用的记录号
};

/** 任务计划程序通过 ValueQueries 传入的事件参数 */
struct EventArgs {
    unsigned long event_id = 0;       ///< 事件 ID
    std::wstring system_time;         ///< Event/System/TimeCreated/@SystemTime
    std::wstring computer;            ///< Event/System/Computer
    std::wstring provider;            ///< Event/System/Provider/@Name
    unsigned long long record_id = 0; ///< Event/System/EventRecordID
    bool valid = false;               ///< 所有字段是否已成功解析
};

/** 将宽字符串转换为 UTF-8 编码字符串 */
std::string wide_to_utf8(std::wstring_view wstr);

/**
 * 初始化调试控制台为 UTF-8 编码
 * 仅在 SN_DEBUG_TIMING 定义时由调用点通过 #ifdef 控制调用
 */
void init_debug_console_utf8();

/**
 * 诊断版本等待用户按键
 * 仅在 SN_DEBUG_TIMING 定义时生效，Release 版本为空操作
 */
void debug_wait_if_enabled();

/**
 * 查询最新的指定事件ID的系统日志
 *
 * @param event_id Windows 事件 ID (如 41, 1074, 6005 等)
 * @param info     输出参数，存储查询结果
 * @return true 查询成功, false 查询失败
 */
bool query_latest_event(unsigned long event_id, EventInfo& info);

/** 普通通知沿用配置，事件通知要求业务回执，补发另用较长超时。 */
enum class Delivery { Configured, Event, Replay };

/**
 * 通过 Server酱 发送通知
 *
 * @param title 通知标题 (UTF-8, 支持 Markdown)
 * @param desp  通知内容 (UTF-8, 支持 Markdown)
 * @return true 发送成功, false 发送失败
 */
bool send_serverchan_notify(const std::string& title, const std::string& desp,
                            Delivery delivery = Delivery::Configured);

/**
 * 通过钉钉机器人 Webhook 发送通知
 *
 * 从 config.ini [dingtalk] 节读取 webhook 和 secret 配置
 * 若 secret 不为空，自动计算 HMAC-SHA256 加签
 *
 * @param title 通知标题 (UTF-8, 支持 Markdown)
 * @param desp  通知内容 (UTF-8, 支持 Markdown)
 * @return true 发送成功, false 发送失败
 */
bool send_dingtalk_notify(const std::string& title, const std::string& desp,
                          Delivery delivery = Delivery::Configured);

/**
 * 统一通知入口：根据 config.ini 配置自动选择推送渠道
 *
 * 根据主通道和通知策略选择渠道，任一渠道按指定确认模式成功即返回 true。
 *
 * @param title 通知标题 (UTF-8, 支持 Markdown)
 * @param desp  通知内容 (UTF-8, 支持 Markdown)
 */
bool send_notify(const std::string& title, const std::string& desp,
                 Delivery delivery = Delivery::Configured);

/** 从 System 日志补发未确认的四类事件。 */
int replay_events();

/**
 * 解析命令行参数中的事件信息
 * 读取 --event-id / --record / --time / --computer / --provider。
 *
 * @param argc 命令行参数数量
 * @param argv 命令行参数
 * @param out  输出参数，存储解析结果
 * @return true 任意字段解析成功, false 无相关参数
 */
bool parse_event_args(int argc, wchar_t* argv[], EventArgs& out);

/** 实时处理任务传入的事件，缺少参数时回退到最新匹配记录。 */
int process_event_notify(unsigned long event_id, const EventArgs* args = nullptr);
