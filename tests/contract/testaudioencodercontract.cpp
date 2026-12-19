// 用假编码器执行一遍音频契约；libavcodec 的 AAC 实现会在 tests/codec 里跑同一套断言。

#include "contract/audioencodercontract.h"
#include "fake/fakeencoders.h"

#include <gtest/gtest.h>

namespace hydrocap {
namespace {

TEST(AudioEncoderContractTest, FakeEncoderSatisfiesContract)
{
    const media::HydrocapAudioFormat format{48000, 2, media::HydrocapSampleFormat::S16,
                                          media::HydrocapChannelLayout::Stereo};
    test::runAudioEncoderContract(
        "HydrocapFakeAudioEncoder", []() -> std::unique_ptr<port::IHydrocapAudioEncoder> {
            return std::make_unique<test::HydrocapFakeAudioEncoder>();
        },
        format);
}

} // namespace
} // namespace hydrocap
