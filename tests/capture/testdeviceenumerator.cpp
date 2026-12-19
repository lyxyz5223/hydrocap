// Win32 设备枚举器的音频部分：跑在环境里的真实端点上。
//
// 与音频源测试同一套原则：拿不到端点时 GTEST_SKIP，而不是红——没有声卡的构建机上，
// "这个功能没被测到"和"这个功能坏了"是两件事。
//
// 这一组只验"枚举出来的东西能不能被采集源直接用"：id 就是端点 id、名称非空、
// 回环标记与方向一致、默认设备每个方向最多一个。格式协商本身由 prepare() 的用例负责。

#include "capture/hydrocapwasapiaudiosource.h"
#include "capture/hydrocapwindowsdeviceenumerator.h"

#include "hydrocap/media/hydrocapmediakind.h"
#include "hydrocap/port/ihydrocapdeviceenumerator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace hydrocap {
namespace {

using port::HydrocapDeviceInfo;

/**
 * @brief 枚举一次音频设备，把成败原样交给调用方。
 * @return 成功时携带非空列表；失败时携带枚举器的错误。
 * @note 不在这里 GTEST_SKIP：跳过宏只能用在返回 void 的用例体里，
 *       放进辅助函数会被展开成 `return;`，和返回值冲突。
 */
HydrocapResult<std::vector<HydrocapDeviceInfo>> enumerateAudio()
{
    const std::unique_ptr<port::IHydrocapDeviceEnumerator> enumerator =
        capture::createWin32DeviceEnumerator();
    return enumerator->audioDevices();
}

TEST(DeviceEnumeratorTest, AudioDevicesCarryIdKindAndName)
{
    const HydrocapResult<std::vector<HydrocapDeviceInfo>> result = enumerateAudio();
    if (!result.ok()) {
        GTEST_SKIP() << "枚举音频设备失败（构建机可能没有活动端点）："
                     << result.status().message();
    }
    const std::vector<HydrocapDeviceInfo>& devices = result.value();
    ASSERT_FALSE(devices.empty()) << "audioDevices() 返回成功就必须至少有一项";

    for (const HydrocapDeviceInfo& device : devices) {
        EXPECT_FALSE(device.id.empty()) << "id 要能原样回传给采集源";
        EXPECT_FALSE(device.displayName.empty()) << "下拉框里不能出现空名字";
        EXPECT_EQ(device.kind, media::HydrocapMediaKind::Audio)
            << "视频设备混进音频列表，UI 会把它列给麦克风选择";

        // 混音格式允许读不到：契约是"读不到就留 0，UI 显示 —"（docs/04 §8.6），
        // 所以不能要求两个字段为正——那只会逼实现去编一个数字。
        // 这条断言钉的是"成对"：fillNativeFormat 只在采样率与通道数都为正时一次写两个，
        // 任一为 0 就两个都不写。守的是这个不变量，不是设备上报的数值本身。
        // 它抓不到"当前实现半途失败"（两条赋值相邻、进不进由同一个 if 决定），价值在未来回归：
        // 谁把赋值拆成两个分支、或新增字段单独填，这里会立刻红。
        EXPECT_EQ(device.sampleRate == 0, device.channels == 0)
            << "采样率与通道数要么都有、要么都没有（0 表示读不到）：实际 "
            << device.sampleRate << " Hz / " << device.channels << " ch";
    }
}

TEST(DeviceEnumeratorTest, LoopbackMarkersAndDefaultsStayConsistent)
{
    const HydrocapResult<std::vector<HydrocapDeviceInfo>> result = enumerateAudio();
    if (!result.ok()) {
        GTEST_SKIP() << "枚举音频设备失败：" << result.status().message();
    }
    const std::vector<HydrocapDeviceInfo>& devices = result.value();

    // 默认设备每个方向只有一个（实现按 eConsole 角色取），所以任何方向标出两个以上就是写错了。
    const auto countDefaults = [&devices](bool loopback) {
        return std::count_if(devices.begin(), devices.end(), [loopback](const HydrocapDeviceInfo& d) {
            return d.isDefault && d.isLoopback == loopback;
        });
    };
    EXPECT_LE(countDefaults(false), 1) << "采集方向（麦克风）最多一个默认端点";
    EXPECT_LE(countDefaults(true), 1) << "回放方向最多一个默认端点";

    // 上面这条抓不住"两个方向的 isLoopback 整体对调"：对调之后每个方向仍然各有一个默认设备，
    // 两个 EXPECT_LE 全都通过。顺序能抓住：实现按 eCapture（麦克风）在前、eRender（回放）
    // 在后拼接两个方向，标记写反时采集设备会被标成回环、排到回放设备后面，顺序立刻不成立。
    std::size_t lastCapture = 0;
    std::size_t firstLoopback = devices.size();
    bool hasCapture = false;
    bool hasLoopback = false;
    for (std::size_t i = 0; i < devices.size(); ++i) {
        if (devices[i].isLoopback) {
            if (!hasLoopback) {
                firstLoopback = i;
                hasLoopback = true;
            }
        } else {
            lastCapture = i;
            hasCapture = true;
        }
    }
    if (hasCapture && hasLoopback) {
        EXPECT_LT(lastCapture, firstLoopback)
            << "枚举顺序应为麦克风在前、回放在后（docs/04 §8.6）；"
               "这条同时钉住 isLoopback 没有整体写反——写反后采集设备会排到回放设备后面";
    }

    // 同一个 id 不能出现两次：重复项会让下拉框里出现两个一样的设备，选中第二个却打不开设备。
    std::vector<std::string> ids;
    ids.reserve(devices.size());
    for (const HydrocapDeviceInfo& device : devices) {
        ids.push_back(device.id);
    }
    std::sort(ids.begin(), ids.end());
    EXPECT_EQ(std::adjacent_find(ids.begin(), ids.end()), ids.end()) << "同一端点被枚举了两次";
}

TEST(DeviceEnumeratorTest, EnumeratedIdIsAcceptedByTheAudioSource)
{
    const HydrocapResult<std::vector<HydrocapDeviceInfo>> result = enumerateAudio();
    if (!result.ok()) {
        GTEST_SKIP() << "枚举音频设备失败：" << result.status().message();
    }
    const std::vector<HydrocapDeviceInfo>& devices = result.value();

    // 优先麦克风：它不依赖"有没有人在放声音"，回环在静音机器上可能一块都不出包。
    const auto picked = std::find_if(devices.begin(), devices.end(),
                                     [](const HydrocapDeviceInfo& d) { return !d.isLoopback; });
    const HydrocapDeviceInfo& device = picked != devices.end() ? *picked : devices.front();

    capture::HydrocapWasapiSourceOptions options;
    options.sourceId = "wasapi:enumerator-test";
    options.deviceId = device.id;
    options.loopback = device.isLoopback;
    capture::HydrocapWasapiAudioSource source{options};

    // prepare() 只打开再关掉设备、不推帧，是这条契约最轻的验证方式。
    const HydrocapStatus status = source.prepare();

    // 这里验的是"id 认得出来"，不是"这台机器现在能录"。prepare() 有几种与 id 无关的失败原因：
    //   DeviceBusy       设备被别的进程独占；
    //   PermissionDenied 系统没给本进程麦克风权限（E_ACCESSDENIED）；
    //   NotSupported     id 认了，但混音格式不支持（24 位打包、块对齐不符等，见 prepare 实现）。
    // 这三种与 id 无关，跳过并写明原因。
    const HydrocapErrorCode code = status.code();
    if (code == HydrocapErrorCode::DeviceBusy || code == HydrocapErrorCode::PermissionDenied
        || code == HydrocapErrorCode::NotSupported) {
        GTEST_SKIP() << "prepare() 失败，但原因与 id 无关（" << toString(code)
                     << "），这次没法验证：" << status.message();
    }

    // DeviceUnavailable 不能直接跳过：它有两种来源，一个是设备在枚举之后被拔（与 id 无关），
    // 另一个是 GetDevice 对一个"格式合法但不存在"的 id 报 E_NOTFOUND（实测见
    // UnknownIdsMapToDistinctCodes）。后者正是这条用例要抓的契约破裂。
    // 复枚举一次就能分开：id 还在列表里 → 枚举器给得出、采集源打不开，必须红；
    // 不在了 → 设备真的刚被拔，跳过。复枚举本身失败是第三种情况，单独处理（见下）。
    if (code == HydrocapErrorCode::DeviceUnavailable) {
        const HydrocapResult<std::vector<HydrocapDeviceInfo>> again = enumerateAudio();

        // 复枚举失败有两种性质，不能一律判红：
        //   DeviceUnavailable —— 环境判不了。列表为空时枚举器按契约返回它（"系统没有可用的
        //     音频端点"，见 hydrocapwindowsdeviceenumerator.cpp）；"唯一那块设备在两次枚举之间
        //     被拔"正好落在这里，那恰恰是这条用例该跳过的场景。枚举器不可用也归这类。
        //   其余码（Internal 等）—— 刚成功过一次的链路此刻坏了，属于异常，必须红。
        // 注意不能像上一版那样写成 again.ok() && any_of(...)：那样环境失败会被短路成
        // "id 不在列表里"，静默跳过且理由与事实相反。这里即使跳过也把真实状态写清楚，
        // 不假装验证过 id 还在不在。
        if (!again.ok()) {
            if (again.status().code() == HydrocapErrorCode::DeviceUnavailable) {
                GTEST_SKIP() << "复枚举没能给出列表（" << toString(again.status().code()) << "："
                             << again.status().message() << "），无法判断这个 id 是否还在；"
                             << "本次只验证到 prepare() 报 " << toString(code);
            }
            FAIL() << "复枚举失败，且不是设备不可用这类环境原因：" << toString(again.status().code())
                   << "：" << again.status().message();
        }

        const bool stillListed = std::any_of(
            again.value().begin(), again.value().end(),
            [&device](const HydrocapDeviceInfo& d) { return d.id == device.id; });
        ASSERT_FALSE(stillListed)
            << "枚举器给出了这个 id，采集源却说设备不存在（" << status.message()
            << "）：两边对 id 的理解已经不一致";

        // 走到这里说明复枚举成功且列表里确实没有这个 id，才轮到"设备刚被拔"这个解释。
        GTEST_SKIP() << "复枚举成功，但这个 id 已不在活动端点列表里（设备在两次枚举之间被拔），"
                        "这次没法验证："
                     << status.message();
    }

    ASSERT_TRUE(status.ok())
        << (code == HydrocapErrorCode::InvalidArgument
                ? "枚举器给出的 id 采集源认不出来（GetDevice 报 E_INVALIDARG），两边对 id 的理解已经不一致："
                : "prepare() 返回了预期之外的错误：")
        << status.message();

    EXPECT_GT(source.format().sampleRate, 0);
    EXPECT_GT(source.format().channels, 0);
}

TEST(DeviceEnumeratorTest, UnknownIdsMapToDistinctCodes)
{
    // 负向基准：两种坏 id 各自报什么码。本机实测：
    //   根本不是 id 的串            → E_INVALIDARG → InvalidArgument
    //   格式像样但端点不存在         → 0x80070490（E_NOTFOUND）→ DeviceUnavailable
    //
    // 第二条正是上一个用例不能"见到 DeviceUnavailable 就跳过"的原因：一个格式合法的 id
    // 认不出来时，API 报的是"设备不存在"，与"设备刚被拔"同一个码。所以跳过之前必须复枚举
    // 确认那个 id 是否还在列表里。
    // 这里把两种码都钉住：将来系统版本换了返回值，这两条会先红，提醒改的是文档而不是猜。
    struct Case {
        const char* id;
        HydrocapErrorCode expected;
        const char* why;
    };
    const Case cases[] = {
        {"hydrocap-not-an-endpoint", HydrocapErrorCode::InvalidArgument,
         "不是合法 id 的串必须是参数错误，排障时才会去看调用方怎么拼的"},
        {"{0.0.1.00000000}.{11111111-2222-3333-4444-555555555555}",
         HydrocapErrorCode::DeviceUnavailable,
         "格式合法但不存在的端点，GetDevice 报 E_NOTFOUND（0x80070490）"},
    };

    for (const Case& item : cases) {
        capture::HydrocapWasapiSourceOptions options;
        options.sourceId = "wasapi:enumerator-test";
        options.deviceId = item.id;
        capture::HydrocapWasapiAudioSource source{options};

        // prepare() 只协商格式、不推帧；设备认不出来时它在打开设备那一步就返回。
        const HydrocapStatus status = source.prepare();
        EXPECT_EQ(status.code(), item.expected)
            << "id=" << item.id << " 实际返回 " << toString(status.code()) << "：" << status.message()
            << "\n" << item.why;
    }
}

} // namespace
} // namespace hydrocap
