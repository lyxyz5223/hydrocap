// 用假编码器执行一遍契约；真实编码器接入后，在这里再加一个 TEST 即可复用同一套断言。

#include "contract/videoencodercontract.h"
#include "fake/fakeencoders.h"

#include <gtest/gtest.h>

namespace wpsrec {
namespace {

TEST(VideoEncoderContractTest, FakeEncoderSatisfiesContract)
{
    const media::WpsRecVideoFormat format{1280, 720, media::WpsRecPixelFormat::Bgra, {30, 1}};
    test::runVideoEncoderContract(
        "WpsRecFakeVideoEncoder", []() -> std::unique_ptr<port::IWpsRecVideoEncoder> {
            return std::make_unique<test::WpsRecFakeVideoEncoder>();
        },
        format);
}

} // namespace
} // namespace wpsrec
