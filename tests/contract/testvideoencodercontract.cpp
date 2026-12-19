// 用假编码器执行一遍契约；真实编码器接入后，在这里再加一个 TEST 即可复用同一套断言。

#include "contract/videoencodercontract.h"
#include "fake/fakeencoders.h"

#include <gtest/gtest.h>

namespace hydrocap {
namespace {

TEST(VideoEncoderContractTest, FakeEncoderSatisfiesContract)
{
    const media::HydrocapVideoFormat format{1280, 720, media::HydrocapPixelFormat::Bgra, {30, 1}};
    test::runVideoEncoderContract(
        "HydrocapFakeVideoEncoder", []() -> std::unique_ptr<port::IHydrocapVideoEncoder> {
            return std::make_unique<test::HydrocapFakeVideoEncoder>();
        },
        format);
}

} // namespace
} // namespace hydrocap
