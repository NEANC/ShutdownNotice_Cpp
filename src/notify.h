#pragma once

#include <string_view>

/** 指定结果字段时要求渠道确认，无字段时只检查 HTTP 状态。 */
bool response_accepted(unsigned long status, std::string_view body, const wchar_t* field);

/** 按配置选择渠道，串行双发时即使第一条成功也继续执行。 */
template<class ServerChan, class DingTalk>
bool notify_channels(std::string_view mode, std::string_view primary,
                     ServerChan serverchan, DingTalk dingtalk) {
    if (mode == "primary_only" || mode == "failover") {
        const bool server_first = primary == "serverchan";
        const bool sent = server_first ? serverchan() : dingtalk();
        if (sent || mode == "primary_only") return sent;
        return server_first ? dingtalk() : serverchan();
    }
    const bool sent = serverchan();
    return dingtalk() || sent;
}
