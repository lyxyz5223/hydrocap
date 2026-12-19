/**
 * @file testmousehook.cpp
 * @brief 鼠标钩子的生命周期契约：幂等、单实例、卸干净。
 *
 * 这一组不依赖真实鼠标事件（那要靠人点），只钉**状态机**：谁能装、重复装会怎样、
 * 两个实例并存会怎样、卸掉之后还能不能再装。真点击能不能变成光圈归真机目视。
 *
 * 有一处环境前提：`SetWindowsHookEx(WH_MOUSE_LL)` 在某些会话里会被系统拒绝
 * （组策略、安全软件、没有交互式窗口站）。那种情况下 `attach()` 返回
 * `PermissionDenied`——是环境问题，不是代码问题，所以 `GTEST_SKIP`。
 */

#include "capture/hydrocapmousehook.h"

#include <gtest/gtest.h>

namespace hydrocap {
namespace {

/**
 * @brief 这个会话允不允许装全局钩子。
 * @return true 表示被系统拒绝（组策略 / 安全软件 / 没有交互式窗口站）。
 * @note 拆成"先问一句再决定跳不跳"，是因为 `GTEST_SKIP()` 展开成 `return;`，
 *       不能写在有返回值的函数里。
 */
bool hookIsForbidden()
{
    capture::HydrocapMouseHook probe;
    capture::HydrocapClickHotspot scratch;
    const HydrocapStatus status = probe.attach(scratch);
    if (status.code() == HydrocapErrorCode::PermissionDenied) {
        return true;
    }
    probe.detach();
    return false;
}

/** @brief 环境不许装钩子时跳过本用例；其余情况什么都不做。 */
#define REQUIRE_HOOKS_ALLOWED()                                                              \
    do {                                                                                     \
        if (hookIsForbidden()) {                                                             \
            GTEST_SKIP() << "当前会话不许装全局钩子（组策略 / 安全软件 / 无交互式窗口站）"; \
        }                                                                                    \
    } while (0)

TEST(MouseHook, AttachingTwiceToTheSameTableIsAccepted)
{
    // 幂等是有意的：GUI 里"开始"这个槽托盘和按钮都能触发，托盘那条没有 `setEnabled`
    // 那层保护。早先这里返回 FailedPrecondition，于是重入会把"钩子已经装上了"当成失败，
    // 弹框、覆盖状态行，而录制其实好好的。
    capture::HydrocapMouseHook hook;
    capture::HydrocapClickHotspot hotspot;

    REQUIRE_HOOKS_ALLOWED();
    ASSERT_TRUE(hook.attach(hotspot).ok());
    EXPECT_TRUE(hook.installed());

    const HydrocapStatus again = hook.attach(hotspot);
    EXPECT_TRUE(again.ok()) << "同一个表重复装应当当成成功：" << again.message();
    EXPECT_TRUE(hook.installed());

    hook.detach();
    EXPECT_FALSE(hook.installed());
}

TEST(MouseHook, AttachingWhileInstalledWithAnotherTableIsRejected)
{
    // 已经装着却要换一张表：这不是重入，是真的想改投递目标。此时静默改掉会让
    // 调用方以为两张表都在收，直接报错更诚实。
    capture::HydrocapMouseHook hook;
    capture::HydrocapClickHotspot first;
    capture::HydrocapClickHotspot second;

    REQUIRE_HOOKS_ALLOWED();
    ASSERT_TRUE(hook.attach(first).ok());

    const HydrocapStatus status = hook.attach(second);
    EXPECT_EQ(status.code(), HydrocapErrorCode::FailedPrecondition);

    hook.detach();
}

TEST(MouseHook, ASecondInstanceCannotTakeOver)
{
    // 类注释说"一个进程只能有一个"。早先这句只是注释，第二个实例照样能装——
    // 而 SetWindowsHookEx 装两次会用第二个覆盖第一个的返回值，第一个的句柄就漏了。
    capture::HydrocapMouseHook first;
    capture::HydrocapClickHotspot tableA;
    capture::HydrocapClickHotspot tableB;

    REQUIRE_HOOKS_ALLOWED();
    ASSERT_TRUE(first.attach(tableA).ok());

    capture::HydrocapMouseHook second;
    const HydrocapStatus status = second.attach(tableB);
    EXPECT_EQ(status.code(), HydrocapErrorCode::FailedPrecondition)
        << "进程里已经有一个钩子时，第二个实例必须被拒";
    EXPECT_FALSE(second.installed());

    first.detach();
}

TEST(MouseHook, DetachingOneInstanceDoesNotSilenceAnother)
{
    // 这条钉的是 detach() 的清理范围：早先它无条件清全局指针，于是两个实例时
    // 先卸的那个会把另一个的投递目标也清掉——钩子还在系统里，却再也收不到点击。
    REQUIRE_HOOKS_ALLOWED();
    capture::HydrocapMouseHook owner;
    capture::HydrocapClickHotspot table;
    ASSERT_TRUE(owner.attach(table).ok());

    // 造一个"没装着"的实例，让它 detach：不能影响正主。
    capture::HydrocapMouseHook bystander;
    bystander.detach();
    EXPECT_TRUE(owner.installed()) << "无关实例的 detach 不该动到别人的钩子";

    owner.detach();
}

TEST(MouseHook, DetachIsIdempotentAndAllowsReattach)
{
    // GUI 里 detach 会被调到好几次（停止、取消倒计时、收尾），必须幂等；
    // 而且卸掉之后要能重新装上——每录一次都得重新挂。
    capture::HydrocapMouseHook hook;
    capture::HydrocapClickHotspot hotspot;

    // 没装着就 detach：什么都不该发生。
    hook.detach();
    hook.detach();
    EXPECT_FALSE(hook.installed());

    REQUIRE_HOOKS_ALLOWED();
    ASSERT_TRUE(hook.attach(hotspot).ok());
    hook.detach();
    hook.detach();
    EXPECT_FALSE(hook.installed());

    const HydrocapStatus again = hook.attach(hotspot);
    EXPECT_TRUE(again.ok()) << "卸掉之后必须能重新装上：" << again.message();
    hook.detach();
}

TEST(MouseHook, DestructorReleasesTheHook)
{
    // 析构里 detach：否则钩子留在系统里，进程退出前每次鼠标移动都要回调一遍。
    capture::HydrocapClickHotspot hotspot;
    {
        REQUIRE_HOOKS_ALLOWED();
        capture::HydrocapMouseHook hook;
        ASSERT_TRUE(hook.attach(hotspot).ok());
    }
    // 上一个实例销毁后，新实例必须能装上（全局占用已经释放）。
    capture::HydrocapMouseHook next;
    const HydrocapStatus status = next.attach(hotspot);
    EXPECT_TRUE(status.ok()) << "前一个实例析构后应当释放了全局占用：" << status.message();
    next.detach();
}

} // namespace
} // namespace hydrocap
