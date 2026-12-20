#include "../src/notify.h"

#include <cstdio>
#include <string>

/** 在 Release 下也检查断言，失败时打印具体表达式。 */
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAIL: %s\n", #expr); return 1; } } while (false)

/** 验证 HTTP、业务状态码和主备渠道调用顺序。 */
int main() {
    CHECK(response_accepted(200, R"({"code":0,"message":"OK"})", L"code"));
    CHECK(response_accepted(200, R"({"errcode" : 0, "errmsg":"ok"})", L"errcode"));
    CHECK(!response_accepted(503, R"({"code":0})", L"code"));
    CHECK(!response_accepted(200, R"({"code":1,"data":{"code":0}})", L"code"));
    CHECK(!response_accepted(200, R"({"code":0,"errcode":310000})", L"errcode"));
    CHECK(!response_accepted(200, R"({"errcode":"0"})", L"errcode"));
    CHECK(!response_accepted(200, R"({"code":0)", L"code"));
    CHECK(!response_accepted(200, "", L"code"));
    CHECK(response_accepted(204, "", nullptr));

    std::string calls;
    auto serverchan = [&] { calls += 'S'; return true; };
    auto dingtalk = [&] { calls += 'D'; return false; };
    CHECK(!notify_channels("primary_only", "dingtalk", serverchan, dingtalk));
    CHECK(calls == "D");
    calls.clear();
    CHECK(notify_channels("failover", "dingtalk", serverchan, dingtalk));
    CHECK(calls == "DS");
    calls.clear();
    CHECK(notify_channels("failover", "serverchan", serverchan, dingtalk));
    CHECK(calls == "S");
    calls.clear();
    CHECK(notify_channels("both_sequential", "dingtalk", serverchan, dingtalk));
    CHECK(calls == "SD");
    CHECK(!notify_channels("both_sequential", "serverchan", dingtalk, dingtalk));
}
