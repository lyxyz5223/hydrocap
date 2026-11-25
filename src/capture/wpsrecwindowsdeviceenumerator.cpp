#include "capture/wpsrecwindowsdeviceenumerator.h"

#include "capture/wpsrecgdiscreengrabber.h"

#include <windows.h>

#include <string>
#include <vector>

namespace wpsrec::capture {
namespace {

/**
 * @brief 宽字符转 UTF-8。
 * @param[in] text 以 0 结尾的宽字符串，可为 nullptr。
 * @return 转换后的 UTF-8 字符串；输入为空或转换失败时返回空串。
 */
std::string toUtf8(const wchar_t* text)
{
    if (text == nullptr || text[0] == L'\0') {
        return {};
    }
    // 长度含结尾 0，所以缓冲区也要按含 0 的字节数申请，转换完再砍掉那一格。
    const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1) {
        return {};
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), length, nullptr, nullptr) <= 0) {
        return {};
    }
    result.resize(static_cast<std::size_t>(length - 1));
    return result;
}

/**
 * @brief EnumDisplayMonitors 的上下文。
 */
struct WpsRecMonitorContext {
    std::vector<port::WpsRecDeviceInfo>* devices{nullptr}; /**< 输出列表。 */
    int index{0};                                         /**< 显示器序号，用于稳定 id。 */
};

/**
 * @brief 显示器枚举回调。
 * @param[in] monitor 显示器句柄。
 * @param[in] unusedDc 未使用的 DC。
 * @param[in] unusedRect 未使用的区域。
 * @param[in] param WpsRecMonitorContext 指针。
 * @return TRUE 表示继续枚举。
 */
BOOL CALLBACK collectMonitor(HMONITOR monitor, HDC unusedDc, LPRECT unusedRect, LPARAM param)
{
    (void)unusedDc;
    (void)unusedRect;
    auto* context = reinterpret_cast<WpsRecMonitorContext*>(param);
    if (context == nullptr || context->devices == nullptr) {
        return FALSE;
    }

    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info) == FALSE) {
        return TRUE; // 单个显示器取信息失败不影响其它显示器
    }

    port::WpsRecDeviceInfo device;
    // id 用序号而不是设备名：设备名（\\.\DISPLAY1）会随插拔顺序变化，序号在本机更稳定
    device.id = "monitor:" + std::to_string(context->index);
    device.displayName = toUtf8(info.szDevice);
    if (device.displayName.empty()) {
        device.displayName = "显示器 " + std::to_string(context->index + 1);
    }
    if ((info.dwFlags & MONITORINFOF_PRIMARY) != 0) {
        device.displayName += "（主屏）";
        device.isDefault = true;
    }
    device.kind = media::WpsRecMediaKind::Video;
    device.width = info.rcMonitor.right - info.rcMonitor.left;
    device.height = info.rcMonitor.bottom - info.rcMonitor.top;

    context->devices->push_back(std::move(device));
    ++context->index;
    return TRUE;
}

/**
 * @brief Win32 设备枚举器。
 */
class WpsRecWin32DeviceEnumerator final : public port::IWpsRecDeviceEnumerator {
public:
    WpsRecResult<std::vector<port::WpsRecDeviceInfo>> videoDevices() const override
    {
        // 枚举分辨率必须在 DPI 感知之后，否则 200% 缩放的主机会报成一半尺寸
        (void)enablePerMonitorDpiAwareness();

        std::vector<port::WpsRecDeviceInfo> devices;
        WpsRecMonitorContext context;
        context.devices = &devices;

        if (EnumDisplayMonitors(nullptr, nullptr, &collectMonitor,
                                reinterpret_cast<LPARAM>(&context))
            == FALSE) {
            return WpsRecStatus{WpsRecErrorCode::DeviceUnavailable, "枚举显示器失败"};
        }
        if (devices.empty()) {
            return WpsRecStatus{WpsRecErrorCode::DeviceUnavailable, "系统没有可用的显示器"};
        }
        return devices;
    }

    WpsRecResult<std::vector<port::WpsRecDeviceInfo>> audioDevices() const override
    {
        // 采集源本身已经在了（src/capture/wpsrecwasapiaudiosource），缺的是这一层端点枚举：
        // EnumAudioEndpoints + 读友好名属性。留给 S5-2 的"选麦克风"，在那之前只能选默认设备。
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "音频设备枚举尚未实现，目前只能使用默认设备"};
    }

    WpsRecStatus subscribeChanges(void (*callback)(void*), void* user) override
    {
        (void)callback;
        (void)user;
        // 热插拔通知需要挂 WM_DISPLAYCHANGE 或实现 IDisplayConfig 回调；
        // 在实现之前明确返回 NotSupported，让调用方退化为手动刷新（这是接口允许的降级路径）。
        return {WpsRecErrorCode::NotSupported, "尚未实现显示器热插拔订阅"};
    }
};

} // namespace

std::unique_ptr<port::IWpsRecDeviceEnumerator> createWin32DeviceEnumerator()
{
    return std::make_unique<WpsRecWin32DeviceEnumerator>();
}

} // namespace wpsrec::capture
