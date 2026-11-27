// worker 主循环里两个判断的单元测试。
//
// 循环本身（200 ms 轮询、刷 session.json、管道收发）由端到端手工验证；
// 这里钉住的是"收到一行该做什么"和"会话自己结束时用什么退出码"——
// 这两处一旦判错，表现是"脚本停了但录制还在跑"或者"停止请求被忽略"。

#include "cli/wpsrecliworker.h"

#include <gtest/gtest.h>

namespace wpsrec::cli {
namespace {

TEST(CliWorkerTest, StopCommandIsRecognisedByItsCmdField)
{
    EXPECT_EQ(classifyWorkerRequest(R"({"cmd":"stop"})"), WpsRecWorkerCommand::Stop);
    EXPECT_EQ(classifyWorkerRequest(R"({"cmd":"stop","note":"x"})"), WpsRecWorkerCommand::Stop);
}

TEST(CliWorkerTest, StatusIsTheDefaultForKnownAndUnknownCommands)
{
    EXPECT_EQ(classifyWorkerRequest(R"({"cmd":"status"})"), WpsRecWorkerCommand::Status);
    EXPECT_EQ(classifyWorkerRequest("{\"cmd\":\"pause\"}"), WpsRecWorkerCommand::Unknown);
    EXPECT_EQ(classifyWorkerRequest("{"), WpsRecWorkerCommand::Unknown);
    EXPECT_EQ(classifyWorkerRequest(""), WpsRecWorkerCommand::Unknown);
}

TEST(CliWorkerTest, WordStopInAnotherFieldDoesNotStopTheRecording)
{
    // 回归：早期实现用 `find("\"stop\"")` 子串匹配，这条请求会把录制停掉。
    EXPECT_EQ(classifyWorkerRequest(R"({"note":"stop"})"), WpsRecWorkerCommand::Unknown);
    EXPECT_EQ(classifyWorkerRequest(R"({"cmd":"status","message":"do not stop"})"),
              WpsRecWorkerCommand::Status);
}

TEST(CliWorkerTest, NestedCmdFieldIsNotMistakenForTheTopLevelOne)
{
    // 回归：findValueStart 以前用 document.find("\"cmd\""), 取第一个子串，
    // 于是嵌套对象里的 cmd 会被当成请求本身。合法 JSON，但读错了层级。
    EXPECT_EQ(classifyWorkerRequest(R"({"extra":{"cmd":"stop"},"cmd":"status"})"),
              WpsRecWorkerCommand::Status);
    EXPECT_EQ(classifyWorkerRequest(R"({"extra":{"cmd":"status"},"cmd":"stop"})"),
              WpsRecWorkerCommand::Stop);
    // 只有嵌套、顶层没有：认不出来，不能把别人的 stop 当自己的。
    EXPECT_EQ(classifyWorkerRequest(R"({"extra":{"cmd":"stop"}})"), WpsRecWorkerCommand::Unknown);
    // 出现在字符串值里面的键名同样不算。这一条用普通字面量写：同样的内容写成
    // 带反斜杠的 raw literal 时，这一行会报 C2017（非法转义序列），实测如此。
    EXPECT_EQ(classifyWorkerRequest("{\"note\":\"{\\\"cmd\\\":\\\"stop\\\"}\",\"cmd\":\"status\"}"),
              WpsRecWorkerCommand::Status);
}

TEST(CliWorkerTest, OnlyCompletedAndFailedEndTheLoop)
{
    EXPECT_EQ(workerExitCodeForState(port::WpsRecSessionState::Completed), 0);
    EXPECT_EQ(workerExitCodeForState(port::WpsRecSessionState::Failed), 4);

    EXPECT_FALSE(workerExitCodeForState(port::WpsRecSessionState::Idle).has_value());
    EXPECT_FALSE(workerExitCodeForState(port::WpsRecSessionState::Preparing).has_value());
    EXPECT_FALSE(workerExitCodeForState(port::WpsRecSessionState::Recording).has_value());
    EXPECT_FALSE(workerExitCodeForState(port::WpsRecSessionState::Paused).has_value());
    EXPECT_FALSE(workerExitCodeForState(port::WpsRecSessionState::Finalizing).has_value());
}

} // namespace
} // namespace wpsrec::cli
