// 接口契约的"编译期断言"。
//
// 这些 static_assert 保护的是架构本身：
//   * 接口必须是抽象类、虚析构、不可拷贝（否则会产生切片/浅拷贝）
//   * 帧必须以 const 引用传递（否则模块可能偷偷改别人的数据）
//   * 编码器/封装器的方法签名不能悄悄改动（改了这里就红）
//
// 谁把 public 头文件里的签名改坏了，这个文件第一时间编译失败。

#include "hydrocap/hydrocap.h"

#include <gtest/gtest.h>

#include <type_traits>
#include <vector>

namespace hydrocap {
namespace {

using port::IHydrocapEncoder;
using port::IHydrocapMediaSource;
using port::IHydrocapMuxer;
using port::IHydrocapRecordingSession;
using port::IHydrocapVideoEncoder;
using port::IHydrocapVideoFrameSink;
using port::IHydrocapVideoSource;

static_assert(std::is_abstract_v<IHydrocapMediaSource>);
static_assert(std::is_abstract_v<IHydrocapVideoSource>);
static_assert(std::is_abstract_v<IHydrocapEncoder>);
static_assert(std::is_abstract_v<IHydrocapVideoEncoder>);
static_assert(std::is_abstract_v<IHydrocapMuxer>);
static_assert(std::is_abstract_v<IHydrocapRecordingSession>);
static_assert(std::is_abstract_v<IHydrocapVideoFrameSink>);

static_assert(std::has_virtual_destructor_v<IHydrocapMediaSource>);
static_assert(std::has_virtual_destructor_v<IHydrocapEncoder>);
static_assert(std::has_virtual_destructor_v<IHydrocapMuxer>);
static_assert(std::has_virtual_destructor_v<IHydrocapRecordingSession>);
static_assert(std::has_virtual_destructor_v<IHydrocapVideoFrameSink>);

static_assert(!std::is_copy_constructible_v<IHydrocapVideoSource>);
static_assert(!std::is_copy_constructible_v<IHydrocapEncoder>);
static_assert(!std::is_copy_constructible_v<IHydrocapMuxer>);
static_assert(!std::is_copy_constructible_v<IHydrocapRecordingSession>);

// 帧必须 const 引用：调用方传进来的帧，下游无权修改
using EncodeVideoSignature = HydrocapStatus (IHydrocapVideoEncoder::*)(
    const media::HydrocapVideoFrame&, port::IHydrocapPacketSink&);
static_assert(std::is_same_v<decltype(&IHydrocapVideoEncoder::encode), EncodeVideoSignature>);

using MuxPacketSignature = HydrocapStatus (IHydrocapMuxer::*)(
    const media::HydrocapEncodedPacket&);
static_assert(std::is_same_v<decltype(&IHydrocapMuxer::writePacket), MuxPacketSignature>);

using StartVideoSignature = HydrocapStatus (IHydrocapVideoSource::*)(IHydrocapVideoFrameSink&);
static_assert(std::is_same_v<decltype(&IHydrocapVideoSource::start), StartVideoSignature>);

// 模态在基接口上就能取到，不需要 dynamic_cast 或额外枚举参数
static_assert(std::is_same_v<decltype(&IHydrocapMediaSource::kind),
                             media::HydrocapMediaKind (IHydrocapMediaSource::*)() const noexcept>);

TEST(InterfaceContractTest, KindIsAvailableThroughBasePointer)
{
    EXPECT_EQ(media::toString(media::HydrocapMediaKind::Video), "video");
    EXPECT_EQ(media::toString(media::HydrocapMediaKind::Audio), "audio");
    EXPECT_EQ(media::toString(media::HydrocapMediaKind::Subtitle), "subtitle");
}

TEST(SessionStateTest, StateNamesAreStable)
{
    // CLI 的 --json 输出与日志都依赖这些字符串，不允许随手改名
    EXPECT_EQ(port::toString(port::HydrocapSessionState::Idle), "idle");
    EXPECT_EQ(port::toString(port::HydrocapSessionState::Recording), "recording");
    EXPECT_EQ(port::toString(port::HydrocapSessionState::Paused), "paused");
    EXPECT_EQ(port::toString(port::HydrocapSessionState::Finalizing), "finalizing");
    EXPECT_EQ(port::toString(port::HydrocapSessionState::Completed), "completed");
    EXPECT_EQ(port::toString(port::HydrocapSessionState::Failed), "failed");
}

TEST(InterfaceContractTest, StatusIsCheapToCopyAndCompareByCode)
{
    const HydrocapStatus a{HydrocapErrorCode::IoError, "disk full"};
    const HydrocapStatus b = a;
    EXPECT_EQ(a.code(), b.code());
    EXPECT_FALSE(b.ok());
}

} // namespace
} // namespace hydrocap
