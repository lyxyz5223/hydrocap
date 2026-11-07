// 接口契约的"编译期断言"。
//
// 这些 static_assert 保护的是架构本身：
//   * 接口必须是抽象类、虚析构、不可拷贝（否则会产生切片/浅拷贝）
//   * 帧必须以 const 引用传递（否则模块可能偷偷改别人的数据）
//   * 编码器/封装器的方法签名不能悄悄改动（改了这里就红）
//
// 谁把 public 头文件里的签名改坏了，这个文件第一时间编译失败。

#include "wpsrec/wpsrec.h"

#include <gtest/gtest.h>

#include <type_traits>
#include <vector>

namespace wpsrec {
namespace {

using port::IWpsRecEncoder;
using port::IWpsRecMediaSource;
using port::IWpsRecMuxer;
using port::IWpsRecRecordingSession;
using port::IWpsRecVideoEncoder;
using port::IWpsRecVideoFrameSink;
using port::IWpsRecVideoSource;

static_assert(std::is_abstract_v<IWpsRecMediaSource>);
static_assert(std::is_abstract_v<IWpsRecVideoSource>);
static_assert(std::is_abstract_v<IWpsRecEncoder>);
static_assert(std::is_abstract_v<IWpsRecVideoEncoder>);
static_assert(std::is_abstract_v<IWpsRecMuxer>);
static_assert(std::is_abstract_v<IWpsRecRecordingSession>);
static_assert(std::is_abstract_v<IWpsRecVideoFrameSink>);

static_assert(std::has_virtual_destructor_v<IWpsRecMediaSource>);
static_assert(std::has_virtual_destructor_v<IWpsRecEncoder>);
static_assert(std::has_virtual_destructor_v<IWpsRecMuxer>);
static_assert(std::has_virtual_destructor_v<IWpsRecRecordingSession>);
static_assert(std::has_virtual_destructor_v<IWpsRecVideoFrameSink>);

static_assert(!std::is_copy_constructible_v<IWpsRecVideoSource>);
static_assert(!std::is_copy_constructible_v<IWpsRecEncoder>);
static_assert(!std::is_copy_constructible_v<IWpsRecMuxer>);
static_assert(!std::is_copy_constructible_v<IWpsRecRecordingSession>);

// 帧必须 const 引用：调用方传进来的帧，下游无权修改
using EncodeVideoSignature = WpsRecStatus (IWpsRecVideoEncoder::*)(
    const media::WpsRecVideoFrame&, port::IWpsRecPacketSink&);
static_assert(std::is_same_v<decltype(&IWpsRecVideoEncoder::encode), EncodeVideoSignature>);

using MuxPacketSignature = WpsRecStatus (IWpsRecMuxer::*)(
    const media::WpsRecEncodedPacket&);
static_assert(std::is_same_v<decltype(&IWpsRecMuxer::writePacket), MuxPacketSignature>);

using StartVideoSignature = WpsRecStatus (IWpsRecVideoSource::*)(IWpsRecVideoFrameSink&);
static_assert(std::is_same_v<decltype(&IWpsRecVideoSource::start), StartVideoSignature>);

// 模态在基接口上就能取到，不需要 dynamic_cast 或额外枚举参数
static_assert(std::is_same_v<decltype(&IWpsRecMediaSource::kind),
                             media::WpsRecMediaKind (IWpsRecMediaSource::*)() const noexcept>);

TEST(InterfaceContractTest, KindIsAvailableThroughBasePointer)
{
    EXPECT_EQ(media::toString(media::WpsRecMediaKind::Video), "video");
    EXPECT_EQ(media::toString(media::WpsRecMediaKind::Audio), "audio");
    EXPECT_EQ(media::toString(media::WpsRecMediaKind::Subtitle), "subtitle");
}

TEST(SessionStateTest, StateNamesAreStable)
{
    // CLI 的 --json 输出与日志都依赖这些字符串，不允许随手改名
    EXPECT_EQ(port::toString(port::WpsRecSessionState::Idle), "idle");
    EXPECT_EQ(port::toString(port::WpsRecSessionState::Recording), "recording");
    EXPECT_EQ(port::toString(port::WpsRecSessionState::Paused), "paused");
    EXPECT_EQ(port::toString(port::WpsRecSessionState::Finalizing), "finalizing");
    EXPECT_EQ(port::toString(port::WpsRecSessionState::Completed), "completed");
    EXPECT_EQ(port::toString(port::WpsRecSessionState::Failed), "failed");
}

TEST(InterfaceContractTest, StatusIsCheapToCopyAndCompareByCode)
{
    const WpsRecStatus a{WpsRecErrorCode::IoError, "disk full"};
    const WpsRecStatus b = a;
    EXPECT_EQ(a.code(), b.code());
    EXPECT_FALSE(b.ok());
}

} // namespace
} // namespace wpsrec
