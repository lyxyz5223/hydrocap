// 用假封装器执行一遍生命周期契约；libavformat 实现在 tests/mux 里跑同一套断言。

#include "contract/muxercontract.h"
#include "fake/fakemuxer.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>

namespace hydrocap {
namespace {

TEST(MuxerContractTest, FakeMuxerSatisfiesContract)
{
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "hydrocap_fake_muxer_contract.mp4";

    test::runMuxerLifecycleContract(
        "HydrocapFakeMuxer",
        [] {
            return std::unique_ptr<port::IHydrocapMuxer>{std::make_unique<test::HydrocapFakeMuxer>()};
        },
        path);
}

} // namespace
} // namespace hydrocap
