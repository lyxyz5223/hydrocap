// 用假编码器执行一遍音频契约；libavcodec 的 AAC 实现会在 tests/codec 里跑同一套断言。

#include "contract/audioencodercontract.h"
#include "fake/fakeencoders.h"

#include <gtest/gtest.h>

namespace wpsrec {
namespace {

TEST(AudioEncoderContractTest, FakeEncoderSatisfiesContract)
{
    const media::WpsRecAudioFormat format{48000, 2, media::WpsRecSampleFormat::S16,
                                          media::WpsRecChannelLayout::Stereo};
    test::runAudioEncoderContract(
        "WpsRecFakeAudioEncoder", []() -> std::unique_ptr<port::IWpsRecAudioEncoder> {
            return std::make_unique<test::WpsRecFakeAudioEncoder>();
        },
        format);
}

} // namespace
} // namespace wpsrec
