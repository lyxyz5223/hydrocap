#include "capture/hydrocapwindowsdeviceenumerator.h"

#include "capture/hydrocapgdiscreengrabber.h"
#include "capture/hydrocapwasapierrors.h"

#include <windows.h>

// WASAPI 端点枚举：mmdeviceapi 提供 IMMDeviceEnumerator / IMMDevice，
// audioclient 用来读混音格式，propsys 提供 IPropertyStore 与 PROPERTYKEY 类型。
// propkeydef.h 必须先于 functiondiscoverykeys_devpkey.h：后者只使用 DEFINE_PROPERTYKEY 宏，
// 自己不引入定义它的头，缺了会把每一行属性键都当成函数声明来解析。
#include <audioclient.h>
#include <propsys.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>

#include <cstdint>
#include <string>
#include <vector>

namespace hydrocap::capture {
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
 * @brief 读端点的稳定标识。
 * @param[in] device 端点，可为 nullptr。
 * @return 端点的 UTF-8 id（与 IMMDevice::GetId 一致，start 时原样回传）；失败返回空串。
 * @note 这个 id 就是 HydrocapWasapiSourceOptions::deviceId 期望的值：音频源拿到它之后
 *       直接交给 IMMDeviceEnumerator::GetDevice，中间不做任何改写。
 */
std::string endpointId(IMMDevice* device)
{
    if (device == nullptr) {
        return {};
    }
    LPWSTR raw = nullptr;
    if (FAILED(device->GetId(&raw)) || raw == nullptr) {
        return {};
    }
    std::string id = toUtf8(raw);
    CoTaskMemFree(raw);
    return id;
}

/**
 * @brief 读端点属性里的友好名。
 * @param[in] device 端点，可为 nullptr。
 * @return 友好名（如"麦克风 (Realtek Audio)"）；读不到返回空串，由调用方给兜底名。
 * @note 属性不存在时 GetValue 返回 S_OK 且 vt == VT_EMPTY，不能只看 HRESULT。
 */
std::string friendlyName(IMMDevice* device)
{
    if (device == nullptr) {
        return {};
    }
    IPropertyStore* store = nullptr;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || store == nullptr) {
        return {};
    }

    std::string name;
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR) {
        name = toUtf8(value.pwszVal);
    }
    PropVariantClear(&value);
    store->Release();
    return name;
}

/**
 * @brief 读端点的原生混音格式，填进采样率与通道数。
 * @param[in] device 端点。
 * @param[out] info 目标描述，失败时保持不变（字段仍是 0）。
 * @note 这里只取两个字段、不校验完整格式：真正的格式协商由采集源的 prepare() 负责，
 *       枚举阶段多一次拒绝只会让设备在下拉框里凭空消失。激活失败就留 0，UI 显示"—"。
 * @note 两个字段**成对**写：任意一个为 0 就两个都不写。GetMixFormat 的返回值是驱动给的
 *       外部输入，单边为 0（例如 0 Hz 配 2 声道）会让调用方拿着一个"半真半假"的参数去判断
 *       设备能力；归成"读不到"（显示 —）比显示"0 Hz"更接近事实。这只做退化值的归一化，
 *       不判断位深/块对齐/子格式是否可用。
 */
void fillNativeFormat(IMMDevice* device, port::HydrocapDeviceInfo& info)
{
    if (device == nullptr) {
        return;
    }
    IAudioClient* client = nullptr;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(&client)))
        || client == nullptr) {
        return;
    }

    WAVEFORMATEX* format = nullptr;
    if (SUCCEEDED(client->GetMixFormat(&format)) && format != nullptr) {
        if (format->nSamplesPerSec > 0 && format->nChannels > 0) {
            info.sampleRate = static_cast<std::int32_t>(format->nSamplesPerSec);
            info.channels = static_cast<std::uint16_t>(format->nChannels);
        }
        CoTaskMemFree(format);
    }
    client->Release();
}

/**
 * @brief 枚举某一方向的全部活动端点，追加到设备列表。
 * @param[in] enumerator 已创建好的设备枚举器。
 * @param[in] flow       数据方向：eCapture 是麦克风，eRender 是播放设备。
 * @param[in] loopback   写进设备描述的 isLoopback；eRender 一律 true。
 * @param[in,out] devices 输出列表，追加。
 * @return 成功返回 Ok（该方向一个设备都没有也算成功）；枚举失败返回按 HRESULT 映射的错误码。
 * @note 错误码走 mapHresult（capture/hydrocapwasapierrors.h），与采集源同一份映射：
 *       同一个 HRESULT 在枚举器里报"设备不可用"、在采集源里报"没有权限"，排障时会得出
 *       互相矛盾的结论。E_ACCESSDENIED 尤其要区分出来——那是权限问题，不是设备问题。
 * @note 回环不是一个独立端点：录系统声音就是"用回环标志打开某个渲染端点"。
 *       所以 eRender 的设备全部标 isLoopback = true，与音频源的判定一致（options.loopback）。
 */
HydrocapStatus collectAudioEndpoints(IMMDeviceEnumerator* enumerator, EDataFlow flow, bool loopback,
                                   std::vector<port::HydrocapDeviceInfo>& devices)
{
    IMMDeviceCollection* collection = nullptr;
    const HRESULT hr = enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr) || collection == nullptr) {
        return HydrocapStatus{mapHresult(hr),
                            "cannot enumerate audio endpoints: " + formatHresult(hr)};
    }

    // 默认设备拿不到不是错误：某些机器只插了非默认设备，或根本没有默认设备。
    std::string defaultId;
    IMMDevice* defaultDevice = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defaultDevice))
        && defaultDevice != nullptr) {
        defaultId = endpointId(defaultDevice);
        defaultDevice->Release();
    }

    UINT count = 0;
    const HRESULT countResult = collection->GetCount(&count);
    if (FAILED(countResult)) {
        collection->Release();
        return HydrocapStatus{mapHresult(countResult),
                            "cannot read the audio endpoint count: " + formatHresult(countResult)};
    }

    for (UINT index = 0; index < count; ++index) {
        IMMDevice* device = nullptr;
        if (FAILED(collection->Item(index, &device)) || device == nullptr) {
            continue; // 单个端点打不开不影响其余端点
        }

        port::HydrocapDeviceInfo info;
        info.id = endpointId(device);
        if (info.id.empty()) {
            device->Release();
            continue; // 没有 id 的设备没法回传给 start()，列出来只会让用户选了之后失败
        }
        info.displayName = friendlyName(device);
        if (info.displayName.empty()) {
            info.displayName = (loopback ? "扬声器 " : "麦克风 ") + std::to_string(index + 1);
        }
        info.kind = media::HydrocapMediaKind::Audio;
        info.isLoopback = loopback;
        info.isDefault = !defaultId.empty() && info.id == defaultId;
        fillNativeFormat(device, info);

        device->Release();
        devices.push_back(std::move(info));
    }

    collection->Release();
    return HydrocapStatus{};
}

/**
 * @brief EnumDisplayMonitors 的上下文。
 */
struct HydrocapMonitorContext {
    std::vector<port::HydrocapDeviceInfo>* devices{nullptr}; /**< 输出列表。 */
    int index{0};                                         /**< 显示器序号，用于稳定 id。 */
};

/**
 * @brief 显示器枚举回调。
 * @param[in] monitor 显示器句柄。
 * @param[in] unusedDc 未使用的 DC。
 * @param[in] unusedRect 未使用的区域。
 * @param[in] param HydrocapMonitorContext 指针。
 * @return TRUE 表示继续枚举。
 */
BOOL CALLBACK collectMonitor(HMONITOR monitor, HDC unusedDc, LPRECT unusedRect, LPARAM param)
{
    (void)unusedDc;
    (void)unusedRect;
    auto* context = reinterpret_cast<HydrocapMonitorContext*>(param);
    if (context == nullptr || context->devices == nullptr) {
        return FALSE;
    }

    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info) == FALSE) {
        return TRUE; // 单个显示器取信息失败不影响其它显示器
    }

    port::HydrocapDeviceInfo device;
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
    device.kind = media::HydrocapMediaKind::Video;
    device.width = info.rcMonitor.right - info.rcMonitor.left;
    device.height = info.rcMonitor.bottom - info.rcMonitor.top;

    context->devices->push_back(std::move(device));
    ++context->index;
    return TRUE;
}

/**
 * @brief Win32 设备枚举器。
 */
class HydrocapWin32DeviceEnumerator final : public port::IHydrocapDeviceEnumerator {
public:
    HydrocapResult<std::vector<port::HydrocapDeviceInfo>> videoDevices() const override
    {
        // 枚举分辨率必须在 DPI 感知之后，否则 200% 缩放的主机会报成一半尺寸
        (void)enablePerMonitorDpiAwareness();

        std::vector<port::HydrocapDeviceInfo> devices;
        HydrocapMonitorContext context;
        context.devices = &devices;

        if (EnumDisplayMonitors(nullptr, nullptr, &collectMonitor,
                                reinterpret_cast<LPARAM>(&context))
            == FALSE) {
            return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "枚举显示器失败"};
        }
        if (devices.empty()) {
            return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "系统没有可用的显示器"};
        }
        return devices;
    }

    HydrocapResult<std::vector<port::HydrocapDeviceInfo>> audioDevices() const override
    {
        // 枚举器可能被 UI 线程、CLI 主线程或测试线程调用，COM 必须在本线程初始化。
        // RPC_E_CHANGED_MODE 表示本线程已经以另一种套间模型初始化过（例如宿主先调过），
        // 这种情况可以继续用，只是退出时不该 CoUninitialize。
        const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comInitialized = SUCCEEDED(comResult);
        if (!comInitialized && comResult != RPC_E_CHANGED_MODE) {
            // COM 起不来不是设备的问题：映射后多半是 Internal（原始码在 message 里），
            // 而不是报"设备不可用"把用户支去买麦克风。
            return HydrocapStatus{mapHresult(comResult),
                                "CoInitializeEx failed: " + formatHresult(comResult)};
        }

        IMMDeviceEnumerator* enumerator = nullptr;
        const HRESULT createResult =
            CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                             __uuidof(IMMDeviceEnumerator),
                             reinterpret_cast<void**>(&enumerator));
        if (FAILED(createResult) || enumerator == nullptr) {
            if (comInitialized) {
                CoUninitialize();
            }
            return HydrocapStatus{mapHresult(createResult),
                                "cannot create the audio device enumerator: "
                                    + formatHresult(createResult)};
        }

        // 麦克风在前、系统回放在后：UI 的默认选择是麦克风，列表顺序跟着这个偏好走。
        std::vector<port::HydrocapDeviceInfo> devices;
        HydrocapStatus status = collectAudioEndpoints(enumerator, eCapture, false, devices);
        if (!failed(status)) {
            status = collectAudioEndpoints(enumerator, eRender, true, devices);
        }
        enumerator->Release();
        if (comInitialized) {
            CoUninitialize();
        }

        if (failed(status)) {
            return status;
        }
        // 一个活动端点都没有：这是机器状态（没插麦克风、音频服务被停），不是"实现不支持"。
        // 返回空列表也是合法成功，但调用方区分不出"没设备"和"枚举坏了"，明确报错更有用。
        if (devices.empty()) {
            return HydrocapStatus{HydrocapErrorCode::DeviceUnavailable, "系统没有可用的音频端点"};
        }
        return devices;
    }

    HydrocapStatus subscribeChanges(void (*callback)(void*), void* user) override
    {
        (void)callback;
        (void)user;
        // 热插拔通知需要挂 WM_DISPLAYCHANGE 或实现 IDisplayConfig 回调；
        // 在实现之前明确返回 NotSupported，让调用方退化为手动刷新（这是接口允许的降级路径）。
        return {HydrocapErrorCode::NotSupported, "尚未实现显示器热插拔订阅"};
    }
};

} // namespace

std::unique_ptr<port::IHydrocapDeviceEnumerator> createWin32DeviceEnumerator()
{
    return std::make_unique<HydrocapWin32DeviceEnumerator>();
}

} // namespace hydrocap::capture
