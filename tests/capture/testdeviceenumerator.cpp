// Win32 设备枚举器的音频部分：跑在环境里的真实端点上。
//
// 与音频源测试同一套原则：拿不到端点时 GTEST_SKIP，而不是红——没有声卡的构建机上，
// "这个功能没被测到"和"这个功能坏了"是两件事。
//
// 这一组只验"枚举出来的东西能不能被采集源直接用"：id 就是端点 id、名称非空、
// 回环标记与方向一致、默认设备每个方向最多一个。格式协商本身由 prepare() 的用例负责。

#include "capture/wpsrecwasapiaudiosource.h"
#include "capture/wpsrecwindowsdeviceenumerator.h"

#include "wpsrec/media/wpsrecmediakind.h"
#include "wpsrec/port/iwpsrecdeviceenumerator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace wpsrec {
namespace {

using port::WpsRecDeviceInfo;

/**
 * @brief 枚举一次音频设备，把成败原样交给调用方。
 * @return 成功时携带非空列表；失败时携带枚举器的错误。
 * @note 不在这里 GTEST_SKIP：跳过宏只能用在返回 void 的用例体里，
 *       放进辅助函数会被展开成 `return;`，和返回值冲突。
 */
WpsRecResult<std::vector<WpsRecDeviceInfo>> enumerateAudio()
{
    const std::unique_ptr<port::IWpsRecDeviceEnumerator> enumerator =
        capture::createWin32DeviceEnumerator();
    return enumerator->audioDevices();
}

TEST(DeviceEnumeratorTest, AudioDevicesCarryIdKindAndName)
{
    const WpsRecResult<std::vector<WpsRecDeviceInfo>> result = enumerateAudio();
    if (!result.ok()) {
        GTEST_SKIP() << "枚举音频设备失败（构建机可能没有活动端点）："
                     << result.status().message();
    }
    const std::vector<WpsRecDeviceInfo>& devices = result.value();
    ASSERT_FALSE(devices.empty()) << "audioDevices() 返回成功就必须至少有一项";

    for (const WpsRecDeviceInfo& device : devices) {
        EXPECT_FALSE(device.id.empty()) << "id 要能原样回传给采集源";
        EXPECT_FALSE(device.displayName.empty()) << "下拉框里不能出现空名字";
        EXPECT_EQ(device.kind, media::WpsRecMediaKind::Audio)
            << "视频设备混进音频列表，UI 会把它列给麦克风选择";
        EXPECT_GT(device.channels, 0) << "活动端点应该能读到混音格式的通道数";
        EXPECT_GT(device.sampleRate, 0) << "活动端点应该能读到混音格式的采样率";
    }
}

TEST(DeviceEnumeratorTest, LoopbackMarkersAndDefaultsStayConsistent)
{
    const WpsRecResult<std::vector<WpsRecDeviceInfo>> result = enumerateAudio();
    if (!result.ok()) {
        GTEST_SKIP() << "枚举音频设备失败：" << result.status().message();
    }
    const std::vector<WpsRecDeviceInfo>& devices = result.value();

    // 默认设备每个方向只有一个（实现按 eConsole 角色取），所以任何方向标出两个以上就是写错了。
    // 用 isLoopback 分组数，能同时发现"标记写反"和"同一方向标了多个默认"。
    const auto countDefaults = [&devices](bool loopback) {
        return std::count_if(devices.begin(), devices.end(), [loopback](const WpsRecDeviceInfo& d) {
            return d.isDefault && d.isLoopback == loopback;
        });
    };
    EXPECT_LE(countDefaults(false), 1) << "采集方向（麦克风）最多一个默认端点";
    EXPECT_LE(countDefaults(true), 1) << "回放方向最多一个默认端点";

    // 同一个 id 不能出现两次：重复项会让下拉框里出现两个一样的设备，选中第二个却打不开设备。
    std::vector<std::string> ids;
    ids.reserve(devices.size());
    for (const WpsRecDeviceInfo& device : devices) {
        ids.push_back(device.id);
    }
    std::sort(ids.begin(), ids.end());
    EXPECT_EQ(std::adjacent_find(ids.begin(), ids.end()), ids.end()) << "同一端点被枚举了两次";
}

TEST(DeviceEnumeratorTest, EnumeratedIdIsAcceptedByTheAudioSource)
{
    const WpsRecResult<std::vector<WpsRecDeviceInfo>> result = enumerateAudio();
    if (!result.ok()) {
        GTEST_SKIP() << "枚举音频设备失败：" << result.status().message();
    }
    const std::vector<WpsRecDeviceInfo>& devices = result.value();

    // 优先麦克风：它不依赖"有没有人在放声音"，回环在静音机器上可能一块都不出包。
    const auto picked = std::find_if(devices.begin(), devices.end(),
                                     [](const WpsRecDeviceInfo& d) { return !d.isLoopback; });
    const WpsRecDeviceInfo& device = picked != devices.end() ? *picked : devices.front();

    capture::WpsRecWasapiSourceOptions options;
    options.sourceId = "wasapi:enumerator-test";
    options.deviceId = device.id;
    options.loopback = device.isLoopback;
    capture::WpsRecWasapiAudioSource source{options};

    // prepare() 只打开再关掉设备、不推帧，是这条契约最轻的验证方式。
    const WpsRecStatus status = source.prepare();
    if (status.code() == WpsRecErrorCode::DeviceBusy) {
        GTEST_SKIP() << "设备被别的进程独占，这次没法验证：" << status.message();
    }
    ASSERT_TRUE(status.ok())
        << "枚举出来的 id 必须能被采集源直接打开（不认 id 会报 InvalidArgument）："
        << status.message();

    EXPECT_GT(source.format().sampleRate, 0);
    EXPECT_GT(source.format().channels, 0);
}

} // namespace
} // namespace wpsrec
