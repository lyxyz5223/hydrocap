#include "capture/hydrocapwasapiaudiosource.h"

#include "capture/hydrocapwasapierrors.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "logging/hydrocaplog.h"

#include <windows.h>

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

namespace hydrocap::capture {
namespace {

class ProcessAudioActivation final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    IActivateAudioInterfaceCompletionHandler, Microsoft::WRL::FtmBase> {
public:
    ~ProcessAudioActivation() override { if (ready) CloseHandle(ready); }

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override
    {
        Microsoft::WRL::ComPtr<IUnknown> object;
        HRESULT activated = E_FAIL;
        result = operation->GetActivateResult(&activated, &object);
        if (SUCCEEDED(result)) {
            result = FAILED(activated) ? activated : object ? object.As(&client) : E_POINTER;
        }
        SetEvent(ready);
        return S_OK;
    }

    HANDLE ready{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    PROPVARIANT activation{};
    HRESULT result{E_FAIL};
    Microsoft::WRL::ComPtr<IAudioClient> client;
};

HRESULT activateProcessAudio(DWORD pid, const std::wstring& expectedPath, IAudioClient** client)
{
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    std::wstring path(32768, L'\0');
    DWORD length = static_cast<DWORD>(path.size());
    const bool identified = QueryFullProcessImageNameW(process, 0, path.data(), &length) != FALSE;
    CloseHandle(process);
    path.resize(length);
    if (!identified || expectedPath.empty() || _wcsicmp(expectedPath.c_str(), path.c_str()) != 0) {
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }
    auto completion = Microsoft::WRL::Make<ProcessAudioActivation>();
    if (!completion || !completion->ready) {
        return E_OUTOFMEMORY;
    }
    completion->params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    completion->params.ProcessLoopbackParams = {pid, PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE};
    completion->activation.vt = VT_BLOB;
    completion->activation.blob.cbSize = sizeof(completion->params);
    completion->activation.blob.pBlobData = reinterpret_cast<BYTE*>(&completion->params);
    Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    const auto status = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        __uuidof(IAudioClient), &completion->activation, completion.Get(), &operation);
    if (FAILED(status)) {
        return status;
    }
    if (WaitForSingleObject(completion->ready, 5000) != WAIT_OBJECT_0) {
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    if (SUCCEEDED(completion->result)) {
        *client = completion->client.Detach();
    }
    return completion->result;
}

/**
 * @brief 由通道数推声道布局。
 * @param[in] channels 通道数。
 * @return 布局；不认识的通道数返回 false。
 */
bool layoutFromChannels(std::uint16_t channels, media::HydrocapChannelLayout& layout) noexcept
{
    switch (channels) {
    case 1: layout = media::HydrocapChannelLayout::Mono; return true;
    case 2: layout = media::HydrocapChannelLayout::Stereo; return true;
    case 6: layout = media::HydrocapChannelLayout::Surround51; return true;
    case 8: layout = media::HydrocapChannelLayout::Surround71; return true;
    default: return false;
    }
}

/**
 * @brief 把 WAVEFORMATEX 翻译成本工程的音频格式。
 * @param[in]  format 设备混音格式。
 * @param[out] out    翻译结果。
 * @return true 表示格式受支持。
 * @note 只接受 PCM 与 IEEE 浮点。WASAPI 共享模式的混音格式实际只有这两种，
 *       其它（例如 8-bit、压缩格式）在共享模式下不会出现。
 */
bool readFormat(const WAVEFORMATEX& format, media::HydrocapAudioFormat& out) noexcept
{
    if (format.nSamplesPerSec == 0 || format.nChannels == 0 || format.nChannels > 8) {
        return false;
    }

    // WAVE_FORMAT_EXTENSIBLE 的 wFormatTag 只是个壳，真正的子格式在 SubFormat 里。
    // 转引用之前必须确认 cbSize 真的描述了扩展部分：cbSize 由驱动给出，属于外部输入，
    // 它对不上时读 SubFormat 就是读越界。正常设备的 GetMixFormat 一律给 22。
    GUID subFormat{};
    if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (static_cast<std::size_t>(format.cbSize)
            < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
            return false;
        }
        subFormat = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format).SubFormat;
    }

    media::HydrocapSampleFormat sampleFormat{};
    if (format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT
        || (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE
            && IsEqualGUID(subFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))) {
        switch (format.wBitsPerSample) {
        case 32: sampleFormat = media::HydrocapSampleFormat::F32; break;
        case 64: sampleFormat = media::HydrocapSampleFormat::F64; break;
        default: return false;
        }
    } else if (format.wFormatTag == WAVE_FORMAT_PCM
               || (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE
                   && IsEqualGUID(subFormat, KSDATAFORMAT_SUBTYPE_PCM))) {
        switch (format.wBitsPerSample) {
        case 16: sampleFormat = media::HydrocapSampleFormat::S16; break;
        // 24 位打包（wBitsPerSample=24、nBlockAlign=3×通道）在 WASAPI 混音格式里确实存在，
        // 但本管线没有任何环节能消费它：编码器一侧的 AVSampleFormat 没有 24 位打包的对应项，
        // 硬当 S32 解码会让每个样本多一个字节，解出来全是噪声（见 libavaudioencoder 的
        // toAvSampleFormat）。所以在这里就明确拒绝，而不是把 S24 当成"源支持"的格式报上去：
        // 那样失败会挪到下游（建流时开编码器失败，或录制中每块都被"格式与 open() 不符"拒掉），
        // 而这条错误带着设备真实位深，用户据此能把设备改成 16/32 位再试。
        // 要真支持 24 位设备，正确做法是在源里把 3 字节符号扩展成 S32，不是在这层假装成 S32。
        case 24: return false;
        case 32: sampleFormat = media::HydrocapSampleFormat::S32; break;
        default: return false;
        }
    } else {
        return false;
    }

    media::HydrocapChannelLayout layout{};
    if (!layoutFromChannels(format.nChannels, layout)) {
        return false;
    }

    out.sampleRate = static_cast<std::int32_t>(format.nSamplesPerSec);
    out.channels = format.nChannels;
    out.sampleFormat = sampleFormat;
    out.layout = layout;
    return out.valid();
}

/**
 * @brief UTF-8 转宽字符串。
 * @param[in] text 输入。
 * @return 宽字符串；输入为空或转换失败时返回空串。
 */
std::wstring toWide(const std::string& text)
{
    if (text.empty()) {
        return {};
    }
    // 长度含结尾 0，所以缓冲区也要按含 0 的字符数申请，转换完再砍掉那一格。
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (length <= 1) {
        return {};
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, result.data(), length) <= 0) {
        return {};
    }
    result.resize(static_cast<std::size_t>(length - 1));
    return result;
}

/**
 * @brief 把采样帧数按采样率换算成纳秒（拆分整秒与余数避免 int64 溢出）。
 */
std::int64_t framesToNs(std::int64_t frames, std::int32_t sampleRate) noexcept
{
    if (sampleRate <= 0 || frames <= 0) {
        return 0;
    }
    const std::int64_t rate = static_cast<std::int64_t>(sampleRate);
    const std::int64_t wholeSeconds = frames / rate;
    const std::int64_t remFrames = frames % rate;
    return wholeSeconds * 1'000'000'000LL + (remFrames * 1'000'000'000LL) / rate;
}

/**
 * @brief 判断 WASAPI 错误是否属于设备热拔出/服务重启类可降级错误。
 */
bool isRecoverableDeviceError(HRESULT hr) noexcept
{
    return hr == AUDCLNT_E_DEVICE_INVALIDATED
        || hr == AUDCLNT_E_SERVICE_NOT_RUNNING
        || hr == AUDCLNT_E_ENDPOINT_CREATE_FAILED;
}

} // namespace

std::int64_t computeWasapiGapFrames(std::int64_t emittedFrames,
                                    std::int64_t observedNs,
                                    std::int32_t sampleRate,
                                    std::int64_t thresholdNs) noexcept
{
    if (sampleRate <= 0 || observedNs <= 0 || emittedFrames < 0 || thresholdNs < 0) {
        return 0;
    }
    const std::int64_t emittedNs = framesToNs(emittedFrames, sampleRate);
    const std::int64_t gapNs = observedNs - emittedNs;
    if (gapNs < thresholdNs) {
        return 0;
    }
    const std::int64_t rate = static_cast<std::int64_t>(sampleRate);
    const std::int64_t wholeSeconds = gapNs / 1'000'000'000LL;
    const std::int64_t remNs = gapNs % 1'000'000'000LL;
    return wholeSeconds * rate + (remNs * rate) / 1'000'000'000LL;
}

/**
 * @brief 单线程独占的状态：COM 对象与设备缓冲信息。
 * @note 放在 Impl 里而不是类成员上，是为了让"这些指针只能在创建它的线程里被碰"
 *       在代码上一眼可见——IAudioClient 是套间绑定的，跨线程用会失败。
 *       采集与 prepare() 的试开各用各的实例，不会并发共享。
 */
struct HydrocapWasapiAudioSource::Impl {
    HANDLE packetReady{nullptr};
    IMMDeviceEnumerator* enumerator{nullptr}; /**< 设备枚举器。 */
    IMMDevice* device{nullptr};               /**< 打开的设备。 */
    IAudioClient* client{nullptr};            /**< 音频客户端。 */
    IAudioCaptureClient* capture{nullptr};    /**< 取包口。 */
    WAVEFORMATEX* mixFormat{nullptr};         /**< 混音格式，CoTaskMemFree 释放。 */
    UINT32 bufferFrames{0};                   /**< 设备缓冲容量（采样帧）。 */
    std::size_t bytesPerFrame{0};             /**< 每个采样帧的字节数。 */
    bool comInitialized{false};               /**< 本线程是否调用过 CoInitializeEx。 */
};

HydrocapWasapiAudioSource::HydrocapWasapiAudioSource(HydrocapWasapiSourceOptions options)
    : m_impl(std::make_unique<Impl>())
    , m_options(std::move(options))
    , m_loopback(m_options.loopback)
{
}

HydrocapWasapiAudioSource::~HydrocapWasapiAudioSource()
{
    (void)stop();
}

HydrocapStatus HydrocapWasapiAudioSource::start(port::IHydrocapAudioFrameSink& sink)
{
    if (m_running.load(std::memory_order_acquire)) {
        return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "audio source is already running"};
    }
    if (m_thread.joinable()) {
        m_thread.join(); // 上一次运行自行结束（设备失效）留下的线程
    }

    m_sink = &sink;
    m_stopRequested.store(false, std::memory_order_release);
    m_emittedFrames.store(0, std::memory_order_relaxed); // pts 每次 start 从 0 算，计数也得跟着归零
    {
        std::lock_guard lock(m_readyMutex);
        m_ready = false;
        m_startStatus = HydrocapStatus{};
    }
    {
        std::lock_guard lock(m_stateMutex);
        m_lastError = HydrocapStatus{};
    }

    m_thread = std::thread(&HydrocapWasapiAudioSource::captureLoop, this);

    HydrocapStatus status;
    {
        std::unique_lock lock(m_readyMutex);
        m_readySignal.wait(lock, [this] { return m_ready; });
        status = m_startStatus;
    }

    if (!status.ok()) {
        // 线程在报告失败之后就会退出，这里 join 掉，避免下一次 start() 撞上 joinable。
        if (m_thread.joinable()) {
            m_thread.join();
        }
        m_sink = nullptr;
    }
    return status;
}

HydrocapStatus HydrocapWasapiAudioSource::stop()
{
    m_stopRequested.store(true, std::memory_order_release);
    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_running.store(false, std::memory_order_release);
    m_sink = nullptr;
    return HydrocapStatus{};
}

media::HydrocapAudioFormat HydrocapWasapiAudioSource::format() const
{
    std::lock_guard lock(m_stateMutex);
    return m_format;
}

port::HydrocapAudioSourceCaps HydrocapWasapiAudioSource::capabilities() const noexcept
{
    // 不加锁：noexcept 函数里 lock 抛异常就是 terminate。三个字段分别是常量与原子量。
    port::HydrocapAudioSourceCaps caps;
    caps.isLoopback = m_loopback;
    caps.nativeSampleRate = m_nativeSampleRate.load(std::memory_order_relaxed);
    caps.nativeChannels = m_nativeChannels.load(std::memory_order_relaxed);
    caps.exclusiveModeRequired = false; // 共享模式，不抢占设备
    return caps;
}

std::string_view HydrocapWasapiAudioSource::sourceId() const noexcept
{
    return m_options.sourceId;
}

bool HydrocapWasapiAudioSource::running() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

std::int64_t HydrocapWasapiAudioSource::emittedFrames() const noexcept
{
    return m_emittedFrames.load(std::memory_order_relaxed);
}

HydrocapStatus HydrocapWasapiAudioSource::lastError() const
{
    std::lock_guard lock(m_stateMutex);
    return m_lastError;
}

void HydrocapWasapiAudioSource::setWarningCallback(
    std::function<void(const HydrocapStatus&)> callback)
{
    std::lock_guard lock(m_stateMutex);
    m_warningCallback = std::move(callback);
}

void HydrocapWasapiAudioSource::emitWarning(const HydrocapStatus& warning) const
{
    std::function<void(const HydrocapStatus&)> callback;
    {
        std::lock_guard lock(m_stateMutex);
        callback = m_warningCallback;
    }
    if (callback) {
        callback(warning);
    }
}

HydrocapStatus HydrocapWasapiAudioSource::prepare()
{
    {
        std::lock_guard lock(m_stateMutex);
        // 幂等：已经准备过，或已经在采集（格式早已确定），都不该再碰设备。
        if (m_prepared || m_running.load(std::memory_order_acquire)) {
            return HydrocapStatus{};
        }
    }

    // COM 对象必须在创建它的线程里使用与释放，所以这次"试开"单独起一条临时线程：
    // 打开设备、读混音格式、立刻关闭，线程结束后结果才可见，与 start() 的采集线程不并发。
    media::HydrocapAudioFormat format{};
    HydrocapStatus status;
    std::thread probe([this, &format, &status] {
        Impl local;
        status = openDeviceCore(local, /*startClient=*/false, format);
        closeImpl(local);
    });
    probe.join();

    if (!status.ok()) {
        return status;
    }

    {
        std::lock_guard lock(m_stateMutex);
        m_format = format;
        m_prepared = true;
    }
    m_nativeSampleRate.store(format.sampleRate, std::memory_order_relaxed);
    m_nativeChannels.store(format.channels, std::memory_order_relaxed);
    return HydrocapStatus{};
}

HydrocapStatus HydrocapWasapiAudioSource::openDevice()
{
    media::HydrocapAudioFormat format{};
    const HydrocapStatus opened = openDeviceCore(*m_impl, /*startClient=*/true, format);
    if (!opened.ok()) {
        return opened;
    }

    {
        std::lock_guard lock(m_stateMutex);
        // prepare() 已经把格式报给调用方，封装器的流描述也按它写好了。真正启动时设备格式
        // 若变了（用户在设置里改了默认格式、换设备），静默按新格式采集只会产出与流描述
        // 不符的文件；这里明确拒绝，让调用方重新准备一次。
        if (m_prepared && format != m_format) {
            return HydrocapStatus{HydrocapErrorCode::NotSupported,
                                "audio device format changed between prepare() and start(): "
                                    + std::to_string(m_format.sampleRate) + " Hz / "
                                    + std::to_string(m_format.channels) + " ch -> "
                                    + std::to_string(format.sampleRate) + " Hz / "
                                    + std::to_string(format.channels) + " ch"};
        }
        m_format = format;
    }
    m_nativeSampleRate.store(format.sampleRate, std::memory_order_relaxed);
    m_nativeChannels.store(format.channels, std::memory_order_relaxed);
    return HydrocapStatus{};
}

HydrocapStatus HydrocapWasapiAudioSource::openDeviceCore(Impl& impl, bool startClient,
                                                     media::HydrocapAudioFormat& outFormat)
{
    // COM 在线程内初始化：IAudioClient 必须在本线程创建与使用。
    // RPC_E_CHANGED_MODE 表示本线程已经以另一种套间模型初始化过（例如宿主先调过），
    // 这种情况可以继续用，只是退出时不该 CoUninitialize。
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(comResult)) {
        impl.comInitialized = true;
    } else if (comResult != RPC_E_CHANGED_MODE) {
        return HydrocapStatus{mapHresult(comResult),
                            "CoInitializeEx failed: " + formatHresult(comResult)};
    }

    HRESULT hr = S_OK;
    WAVEFORMATEX processFormat{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
    const bool processLoopback = m_options.loopback && m_options.loopbackProcessId != 0;
    if (processLoopback) {
        hr = activateProcessAudio(m_options.loopbackProcessId, toWide(m_options.loopbackProcessPath),
                                  &impl.client);
        if (FAILED(hr)) {
            return HydrocapStatus{mapHresult(hr),
                "cannot open application audio; reselect the running application: " + formatHresult(hr)};
        }
    } else {
        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(&impl.enumerator));
        if (FAILED(hr)) {
            return HydrocapStatus{mapHresult(hr),
                                "cannot create the audio device enumerator: " + formatHresult(hr)};
        }

        // 回环录的是渲染设备的输出，所以选设备的方向与"是不是回环"相反。
        const EDataFlow flow = m_options.loopback ? eRender : eCapture;
        if (m_options.deviceId.empty()) {
            hr = impl.enumerator->GetDefaultAudioEndpoint(flow, eConsole, &impl.device);
        } else {
            const std::wstring id = toWide(m_options.deviceId);
            hr = id.empty() ? E_INVALIDARG : impl.enumerator->GetDevice(id.c_str(), &impl.device);
        }
        if (FAILED(hr)) {
            return HydrocapStatus{mapHresult(hr),
                                "no usable audio device for this direction: " + formatHresult(hr)};
        }

        hr = impl.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(&impl.client));
        if (FAILED(hr)) {
            return HydrocapStatus{mapHresult(hr),
                                "cannot activate the audio client: " + formatHresult(hr)};
        }

        hr = impl.client->GetMixFormat(&impl.mixFormat);
        if (FAILED(hr) || impl.mixFormat == nullptr) {
            return HydrocapStatus{mapHresult(hr),
                                "cannot read the device mix format: " + formatHresult(hr)};
        }
    }
    const auto* mixFormat = processLoopback ? &processFormat : impl.mixFormat;

    media::HydrocapAudioFormat format{};
    if (!readFormat(*mixFormat, format)) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "unsupported device mix format: " + std::to_string(mixFormat->nSamplesPerSec)
                                + " Hz / " + std::to_string(mixFormat->nChannels) + " ch / "
                                + std::to_string(mixFormat->wBitsPerSample) + " bit"};
    }

    // 每次拷贝的字节数一律按 nBlockAlign 走，所以先确认它与"位深 × 通道"推出来的一致。
    // 24 位装在 32 位容器里这类格式，wBitsPerSample 报 24 而 nBlockAlign 按 4 字节算；
    // 继续按推算值拷贝，少的会错位、多的会越界读设备缓冲。对不上就明确拒绝。
    const std::size_t expectedBlockAlign = format.bytesPerFrame();
    if (static_cast<std::size_t>(mixFormat->nBlockAlign) != expectedBlockAlign) {
        return HydrocapStatus{HydrocapErrorCode::NotSupported,
                            "device block align does not match its sample format: nBlockAlign="
                                + std::to_string(mixFormat->nBlockAlign) + ", expected="
                                + std::to_string(expectedBlockAlign)};
    }
    impl.bytesPerFrame = expectedBlockAlign;

    DWORD flags = m_options.loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    if (processLoopback) {
        flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
    }
    // 共享模式下 hnsBufferDuration 传 0 表示用设备默认周期；回环也走共享模式，
    // 独占模式会抢走其它程序的音频输出，录屏工具不该这么做。
    hr = impl.client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, mixFormat, nullptr);
    if (FAILED(hr)) {
        return HydrocapStatus{mapHresult(hr),
                            "cannot initialize the audio client: " + formatHresult(hr)};
    }
    if (processLoopback) {
        impl.packetReady = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hr = impl.packetReady ? impl.client->SetEventHandle(impl.packetReady) : HRESULT_FROM_WIN32(GetLastError());
        if (FAILED(hr)) {
            return HydrocapStatus{mapHresult(hr), "cannot set the application audio event: " + formatHresult(hr)};
        }
    }

    hr = impl.client->GetService(__uuidof(IAudioCaptureClient),
                                 reinterpret_cast<void**>(&impl.capture));
    if (FAILED(hr) || impl.capture == nullptr) {
        return HydrocapStatus{mapHresult(hr),
                            "cannot get the capture client: " + formatHresult(hr)};
    }

    if (FAILED(impl.client->GetBufferSize(&impl.bufferFrames))) {
        impl.bufferFrames = 0; // 取不到不影响采集；这个值目前只记录、没有代码读它
    }

    outFormat = format;

    if (!startClient) {
        return HydrocapStatus{}; // prepare() 只协商格式：不启动流，马上就会关闭设备
    }

    hr = impl.client->Start();
    if (FAILED(hr)) {
        return HydrocapStatus{mapHresult(hr),
                            "cannot start the audio client: " + formatHresult(hr)};
    }
    return HydrocapStatus{};
}

void HydrocapWasapiAudioSource::closeImpl(Impl& impl) noexcept
{
    if (impl.client != nullptr) {
        (void)impl.client->Stop(); // 已停止时返回失败也无所谓
    }
    if (impl.capture != nullptr) {
        impl.capture->Release();
        impl.capture = nullptr;
    }
    if (impl.client != nullptr) {
        impl.client->Release();
        impl.client = nullptr;
    }
    if (impl.packetReady) {
        CloseHandle(impl.packetReady);
        impl.packetReady = nullptr;
    }
    if (impl.device != nullptr) {
        impl.device->Release();
        impl.device = nullptr;
    }
    if (impl.enumerator != nullptr) {
        impl.enumerator->Release();
        impl.enumerator = nullptr;
    }
    if (impl.mixFormat != nullptr) {
        CoTaskMemFree(impl.mixFormat);
        impl.mixFormat = nullptr;
    }
    if (impl.comInitialized) {
        CoUninitialize();
        impl.comInitialized = false;
    }
}

void HydrocapWasapiAudioSource::closeDevice() noexcept
{
    if (m_impl == nullptr) {
        return;
    }
    closeImpl(*m_impl);
}

void HydrocapWasapiAudioSource::captureLoop()
{
    const HydrocapStatus opened = openDevice();
    if (opened.ok()) {
        // 先置 running 再通知 start()：否则 start() 成功返回之后、这里执行之前，
        // running() 还是 false——调用方看到的就是"启动了却没在跑"，
        // 此时另一个线程再调 start() 会走到 join 一个正在跑的线程，直接挂住。
        m_running.store(true, std::memory_order_release);
    }
    {
        std::lock_guard lock(m_readyMutex);
        m_startStatus = opened;
        m_ready = true;
    }
    m_readySignal.notify_all();

    if (!opened.ok()) {
        closeDevice();
        return; // start() 会把错误交回调用方
    }

    media::HydrocapAudioFormat format{};
    {
        std::lock_guard lock(m_stateMutex);
        format = m_format;
    }

    std::int64_t framesEmitted = 0; // 累计采样帧，同时是 pts 的唯一来源
    const auto pause = std::chrono::milliseconds{5};
    const std::int64_t maxSilenceChunkFrames =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(format.sampleRate) / 100);
    bool hasOrigin = false;
    std::chrono::steady_clock::time_point originTime{};
    bool hasQpcOrigin = false;
    UINT64 originQpc100ns = 0;
    std::int64_t qpcBaseFrames = 0;
    bool deviceLost = false;
    bool lostWarningSent = false;
    bool formatMismatchLogged = false;
    bool reconnectedPendingAnchor = false;
    bool captureFailed = false;
    bool sinkFailed = false;
    const std::int64_t maxSingleGapFrames =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(format.sampleRate) * 5);
    std::chrono::steady_clock::time_point nextReconnectAttempt{};

    auto deliverSilence = [&](std::int64_t totalFrames) -> bool {
        while (totalFrames > 0) {
            if (m_stopRequested.load(std::memory_order_acquire)) {
                return true;
            }
            const std::int64_t chunk = std::min(totalFrames, maxSilenceChunkFrames);
            const std::int64_t ptsNs = framesToNs(framesEmitted, format.sampleRate);
            std::shared_ptr<media::HydrocapFrameBuffer> buffer;
            try {
                const std::size_t bytes =
                    static_cast<std::size_t>(chunk) * format.bytesPerFrame();
                buffer = media::HydrocapFrameBuffer::allocate(bytes);
            } catch (...) {
                std::lock_guard lock(m_stateMutex);
                m_lastError = HydrocapStatus{HydrocapErrorCode::Internal,
                                             "cannot allocate a silence audio frame buffer"};
                sinkFailed = true;
                return false;
            }
            const media::HydrocapAudioFrame frame(format, media::HydrocapMediaTime{ptsNs}, buffer,
                                                  chunk);
            const HydrocapStatus delivered = m_sink->onAudioFrame(frame);
            framesEmitted += chunk;
            m_emittedFrames.store(framesEmitted, std::memory_order_relaxed);
            if (!delivered.ok()) {
                std::lock_guard lock(m_stateMutex);
                m_lastError = delivered;
                sinkFailed = true;
                return false;
            }
            totalFrames -= chunk;
        }
        return true;
    };

    auto enterDeviceLost = [&](HRESULT hr) {
        logging::log(logging::Level::Warn, "capture.audio",
                     "audio device {} lost ({}); switching to silence fallback and retrying reconnect",
                     m_options.sourceId, formatHresult(hr));
        if (!lostWarningSent) {
            lostWarningSent = true;
            emitWarning(HydrocapStatus{
                mapHresult(hr), "音频设备已断开，已切换为静音继续录制并尝试自动重连"});
        }
        closeDevice();
        deviceLost = true;
        hasQpcOrigin = false;
        formatMismatchLogged = false;
        if (!hasOrigin) {
            hasOrigin = true;
            originTime = std::chrono::steady_clock::now();
        }
        nextReconnectAttempt = std::chrono::steady_clock::now() + std::chrono::seconds{1};
    };

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        if (deviceLost) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
            if (m_stopRequested.load(std::memory_order_acquire)) {
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            const std::int64_t elapsedNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(now - originTime).count();
            const std::int64_t dueFrames =
                computeWasapiGapFrames(framesEmitted, elapsedNs, format.sampleRate, 10'000'000LL);
            if (dueFrames > 0 && !deliverSilence(dueFrames)) {
                break;
            }
            if (now >= nextReconnectAttempt) {
                Impl reopened;
                media::HydrocapAudioFormat reopenedFormat{};
                const HydrocapStatus reopenedStatus =
                    openDeviceCore(reopened, /*startClient=*/true, reopenedFormat);
                if (reopenedStatus.ok() && reopenedFormat == format) {
                    const auto reconnectedAt = std::chrono::steady_clock::now();
                    const std::int64_t catchupElapsedNs =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            reconnectedAt - originTime)
                            .count();
                    const std::int64_t catchupFrames = std::min(
                        computeWasapiGapFrames(framesEmitted, catchupElapsedNs, format.sampleRate,
                                               10'000'000LL),
                        maxSingleGapFrames);
                    if (catchupFrames > 0 && !deliverSilence(catchupFrames)) {
                        closeImpl(reopened);
                        break;
                    }
                    *m_impl = reopened;
                    reopened = Impl{};
                    deviceLost = false;
                    lostWarningSent = false;
                    hasQpcOrigin = false;
                    reconnectedPendingAnchor = true;
                    logging::log(logging::Level::Info, "capture.audio",
                                 "audio device {} reconnected cleanly", m_options.sourceId);
                } else {
                    if (reopenedStatus.ok() && reopenedFormat != format && !formatMismatchLogged) {
                        formatMismatchLogged = true;
                        logging::log(logging::Level::Warn, "capture.audio",
                                     "audio device {} reconnected with changed format ({} Hz / {} ch); keeping silence fallback",
                                     m_options.sourceId, reopenedFormat.sampleRate,
                                     reopenedFormat.channels);
                    }
                    closeImpl(reopened);
                    nextReconnectAttempt = now + std::chrono::seconds{1};
                }
            }
            continue;
        }

        UINT32 pending = 0;
        HRESULT hr = m_impl->capture->GetNextPacketSize(&pending);
        if (FAILED(hr)) {
            if (m_options.recoverOnDeviceLoss && isRecoverableDeviceError(hr)) {
                enterDeviceLost(hr);
                continue;
            }
            std::lock_guard lock(m_stateMutex);
            m_lastError = HydrocapStatus{mapHresult(hr),
                                       "audio capture failed: " + formatHresult(hr)};
            captureFailed = true;
            break;
        }
        if (pending == 0) {
            if (hasOrigin && m_options.loopback) {
                const std::int64_t elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - originTime).count();
                constexpr std::int64_t kIdleTriggerNs = 80'000'000LL;
                constexpr std::int64_t kIdleCushionNs = 20'000'000LL;
                if (elapsedNs - framesToNs(framesEmitted, format.sampleRate) >= kIdleTriggerNs) {
                    const std::int64_t gapFrames = computeWasapiGapFrames(
                        framesEmitted, elapsedNs - kIdleCushionNs, format.sampleRate, 20'000'000LL);
                    if (gapFrames > 0 && !deliverSilence(gapFrames)) {
                        break;
                    }
                }
            }
            // 轮询而不是事件驱动：回环流在部分驱动上不支持事件回调，
            // 5 ms 一次的空转开销远小于"某些机器上完全收不到数据"的代价。
            if (m_impl->packetReady) {
                (void)WaitForSingleObject(m_impl->packetReady, static_cast<DWORD>(pause.count()));
            } else {
                std::this_thread::sleep_for(pause);
            }
            continue;
        }

        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 devicePosition = 0;
        UINT64 qpcPosition = 0;
        hr = m_impl->capture->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) {
            continue; // 竞态：刚查完就被取走了
        }
        if (FAILED(hr)) {
            if (m_options.recoverOnDeviceLoss && isRecoverableDeviceError(hr)) {
                enterDeviceLost(hr);
                continue;
            }
            std::lock_guard lock(m_stateMutex);
            m_lastError = HydrocapStatus{mapHresult(hr),
                                       "audio capture failed: " + formatHresult(hr)};
            captureFailed = true;
            break;
        }

        if (frames == 0) {
            // 0 帧的包不交出去：HydrocapAudioFrame::valid() 对 frameCount == 0 返回 false，
            // 下游会当成非法帧；它也推不动 pts。
            m_impl->capture->ReleaseBuffer(0);
            std::this_thread::sleep_for(pause); // 免得 GetNextPacketSize 一直报非零时空转
            continue;
        }

        std::shared_ptr<media::HydrocapFrameBuffer> buffer;
        try {
            const std::size_t bytes = static_cast<std::size_t>(frames) * m_impl->bytesPerFrame;
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
                // 静音包没有有效数据（指针甚至可能是空），但照样交付：
                // 丢掉它们会让音频时间轴出现空洞，音画从此对不上。
                // allocate() 已经把内存清零，这里不用再 memset。
                buffer = media::HydrocapFrameBuffer::allocate(bytes);
            } else {
                buffer = media::HydrocapFrameBuffer::allocateUninitialized(bytes);
                std::memcpy(buffer->data(), data, bytes);
            }
        } catch (...) {
            m_impl->capture->ReleaseBuffer(frames);
            std::lock_guard lock(m_stateMutex);
            m_lastError = HydrocapStatus{HydrocapErrorCode::Internal,
                                       "cannot allocate an audio frame buffer"};
            sinkFailed = true;
            break;
        }
        m_impl->capture->ReleaseBuffer(frames);

        const auto packetArrival = std::chrono::steady_clock::now();
        const bool qpcValid =
            (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) == 0 && qpcPosition > 0;
        if (!hasOrigin) {
            hasOrigin = true;
            originTime = packetArrival;
            if (qpcValid) {
                hasQpcOrigin = true;
                originQpc100ns = qpcPosition;
                qpcBaseFrames = 0;
            }
        } else {
            if (reconnectedPendingAnchor) {
                reconnectedPendingAnchor = false;
                const std::int64_t elapsedNs =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        packetArrival - originTime)
                        .count();
                const std::int64_t packetDurationNs =
                    framesToNs(static_cast<std::int64_t>(frames), format.sampleRate);
                const std::int64_t targetNs = std::max<std::int64_t>(0, elapsedNs - packetDurationNs);
                const std::int64_t gapFrames = std::min(
                    computeWasapiGapFrames(framesEmitted, targetNs, format.sampleRate, 20'000'000LL),
                    maxSingleGapFrames);
                if (gapFrames > 0 && !deliverSilence(gapFrames)) {
                    break;
                }
                if (qpcValid) {
                    hasQpcOrigin = true;
                    originQpc100ns = qpcPosition;
                    qpcBaseFrames = framesEmitted;
                }
            } else {
                if (!hasQpcOrigin && qpcValid) {
                    hasQpcOrigin = true;
                    originQpc100ns = qpcPosition;
                    qpcBaseFrames = framesEmitted;
                }
                std::int64_t observedNs = 0;
                bool checkGap = false;
                if (hasQpcOrigin && qpcValid && qpcPosition > originQpc100ns) {
                    const UINT64 diff100ns = qpcPosition - originQpc100ns;
                    constexpr UINT64 kMaxSafe100ns =
                        static_cast<UINT64>(std::numeric_limits<std::int64_t>::max() / 100LL);
                    if (diff100ns <= kMaxSafe100ns) {
                        const std::int64_t baseNs = framesToNs(qpcBaseFrames, format.sampleRate);
                        const std::int64_t qpcDeltaNs = static_cast<std::int64_t>(diff100ns) * 100LL;
                        if (qpcDeltaNs <= std::numeric_limits<std::int64_t>::max() - baseNs) {
                            observedNs = baseNs + qpcDeltaNs;
                            checkGap = true;
                        }
                    }
                } else if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0) {
                    const std::int64_t elapsedNs =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            packetArrival - originTime)
                            .count();
                    const std::int64_t packetDurationNs =
                        framesToNs(static_cast<std::int64_t>(frames), format.sampleRate);
                    observedNs = std::max<std::int64_t>(0, elapsedNs - packetDurationNs);
                    checkGap = true;
                }
                if (checkGap) {
                    const std::int64_t gapFrames = std::min(
                        computeWasapiGapFrames(framesEmitted, observedNs, format.sampleRate),
                        maxSingleGapFrames);
                    if (gapFrames > 0) {
                        if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0) {
                            logging::log(
                                logging::Level::Warn, "capture.audio",
                                "audio discontinuity on {} (devicePos={}): injecting {} silence frames",
                                m_options.sourceId, devicePosition, gapFrames);
                        }
                        if (!deliverSilence(gapFrames)) {
                            break;
                        }
                    }
                }
            }
        }

        const std::int64_t ptsNs = framesToNs(framesEmitted, format.sampleRate);
        const media::HydrocapAudioFrame frame(format, media::HydrocapMediaTime{ptsNs}, buffer,
                                            static_cast<std::int64_t>(frames));
        const HydrocapStatus delivered = m_sink->onAudioFrame(frame);
        framesEmitted += static_cast<std::int64_t>(frames);
        m_emittedFrames.store(framesEmitted, std::memory_order_relaxed);
        if (!delivered.ok()) {
            std::lock_guard lock(m_stateMutex);
            m_lastError = delivered;
            sinkFailed = true;
            break;
        }
    }

    // 正常停机时先停音频流再排空残余缓冲包，避免丢失最后几毫秒尾音。
    if (!deviceLost && !sinkFailed && !captureFailed && m_impl->client != nullptr
        && m_impl->capture != nullptr) {
        (void)m_impl->client->Stop();
        for (int drainPass = 0; drainPass < 16; ++drainPass) {
            UINT32 pending = 0;
            if (FAILED(m_impl->capture->GetNextPacketSize(&pending)) || pending == 0) {
                break;
            }
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            const HRESULT drainHr =
                m_impl->capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (drainHr == AUDCLNT_S_BUFFER_EMPTY || FAILED(drainHr)) {
                break;
            }
            if (frames == 0) {
                m_impl->capture->ReleaseBuffer(0);
                break;
            }
            std::shared_ptr<media::HydrocapFrameBuffer> buffer;
            try {
                const std::size_t bytes =
                    static_cast<std::size_t>(frames) * m_impl->bytesPerFrame;
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
                    buffer = media::HydrocapFrameBuffer::allocate(bytes);
                } else {
                    buffer = media::HydrocapFrameBuffer::allocateUninitialized(bytes);
                    std::memcpy(buffer->data(), data, bytes);
                }
            } catch (...) {
                m_impl->capture->ReleaseBuffer(frames);
                break;
            }
            m_impl->capture->ReleaseBuffer(frames);
            const std::int64_t ptsNs = framesToNs(framesEmitted, format.sampleRate);
            const media::HydrocapAudioFrame frame(format, media::HydrocapMediaTime{ptsNs}, buffer,
                                                  static_cast<std::int64_t>(frames));
            const HydrocapStatus delivered = m_sink->onAudioFrame(frame);
            framesEmitted += static_cast<std::int64_t>(frames);
            m_emittedFrames.store(framesEmitted, std::memory_order_relaxed);
            if (!delivered.ok()) {
                break;
            }
        }
    }

    closeDevice();
    m_running.store(false, std::memory_order_release);
}

} // namespace hydrocap::capture
