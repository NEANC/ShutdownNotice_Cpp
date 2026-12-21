#pragma once

#include "common.h"

#include <filesystem>
#include <functional>
#include <vector>

using RecordId = unsigned long long;

/** 日志查询成功但无匹配记录时返回空结果，查询失败时返回 false。 */
struct EventSource {
    std::function<bool(RecordId, EventInfo&)> lookup;  ///< 0 表示最新记录
    std::function<bool(RecordId, RecordId, unsigned long, std::vector<EventInfo>&)> range;
};

extern const EventSource system_events;

using Notify = std::function<bool(const std::string&, const std::string&, Delivery)>;

/** 生成带原始时间和事件编号的消息正文。 */
std::string event_message(const EventInfo& event);

/** 实时任务仅处理指定类型至触发记录，开机补发传入两个零。 */
bool deliver_pending(const std::filesystem::path& path, const EventSource& source,
                     unsigned long only, RecordId through, const Notify& send,
                     unsigned long retry_delay_ms = 15000);
