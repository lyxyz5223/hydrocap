#include "capture/wpsrecwasapiaudiosource.h"

#include "wpsrec/media/wpsrecframebuffer.h"

#include <windows.h>

#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace wpsrec::capture {
namespace {

/**
 * @brief 把 HRESULT 转成可读的十六进制文本。
 * @param[in] hr 待转换的结果码。
 * @return 形如 "0x88890004" 的字符串。
 */
std::string formatHresult(HRESULT hr)
{
    const auto value = static_cast<unsigned long>(hr);
    char buffer[16]{};
    std::snprintf(buffer, sizeof(buffer), "0x%08lX", value);
    return std::string{buffer};
}

/**
 * @brief 把设备返回的 HRESULT 映射成本工程的错误码。
 * @param[in] hr 设备调用结果。
 * @return 对应的错误码。
 * @note 只区分调用方真正能处理的那几类；其余归到 Internal 并带上原始码。
 */
WpsRecErrorCode mapHresult(HRESULT hr) noexcept
{
    switch (hr) {
    case AUDCLNT_E_DEVICE_IN_USE:
        return WpsRecErrorCode::DeviceBusy;
    case AUDCLNT_E_DEVICE_INVALIDATED:
    case AUDCLNT_E_ENDPOINT_CREATE_FAILED:
    case E_NOTFOUND:
        return WpsRecErrorCode::DeviceUnavailable;
    // Windows Audio 服务没在跑（0x88890010）。服务停掉时这台机器上没有任何可用端点，
    // 对调用方来说就是"现在没有可用的音频设备"，与"被拔掉"是同一类处置（重试/换设备）；
    // 报 Internal 会让人以为是库的 bug。原始码仍拼在 message 里，排障时能看出是服务的问题。
    case AUDCLNT_E_SERVICE_NOT_RUNNING:
        return WpsRecErrorCode::DeviceUnavailable;
    case AUDCLNT_E_UNSUPPORTED_FORMAT:
        return WpsRecErrorCode::NotSupported;
    case E_ACCESSDENIED:
        return WpsRecErrorCode::PermissionDenied;
    case E_INVALIDARG:
        // 实测：GetDevice() 拿到一个不存在的设备 id 会返回 0x80070057，而不是"找不到"。
        // 配置里写错了设备 id 属于参数问题，不该报成设备不可用——排障时要能分清这两件事。
        return WpsRecErrorCode::InvalidArgument;
    default:
        return WpsRecErrorCode::Internal;
    }
}

/**
 * @brief 由通道数推声道布局。
 * @param[in] channels 通道数。
 * @return 布局；不认识的通道数返回 false。
 */
bool layoutFromChannels(std::uint16_t channels, media::WpsRecChannelLayout& layout) noexcept
{
    switch (channels) {
    case 1: layout = media::WpsRecChannelLayout::Mono; return true;
    case 2: layout = media::WpsRecChannelLayout::Stereo; return true;
    case 6: layout = media::WpsRecChannelLayout::Surround51; return true;
    case 8: layout = media::WpsRecChannelLayout::Surround71; return true;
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
bool readFormat(const WAVEFORMATEX& format, media::WpsRecAudioFormat& out) noexcept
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

    media::WpsRecSampleFormat sampleFormat{};
    if (format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT
        || (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE
            && IsEqualGUID(subFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))) {
        switch (format.wBitsPerSample) {
        case 32: sampleFormat = media::WpsRecSampleFormat::F32; break;
        case 64: sampleFormat = media::WpsRecSampleFormat::F64; break;
        default: return false;
        }
    } else if (format.wFormatTag == WAVE_FORMAT_PCM
               || (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE
                   && IsEqualGUID(subFormat, KSDATAFORMAT_SUBTYPE_PCM))) {
        switch (format.wBitsPerSample) {
        case 16: sampleFormat = media::WpsRecSampleFormat::S16; break;
        // 24 位打包（wBitsPerSample=24、nBlockAlign=3×通道）在 WASAPI 混音格式里确实存在，
        // 但本管线没有任何环节能消费它：编码器一侧的 AVSampleFormat 没有 24 位打包的对应项，
        // 硬当 S32 解码会让每个样本多一个字节，解出来全是噪声（见 libavaudioencoder 的
        // toAvSampleFormat）。所以在这里就明确拒绝，而不是把 S24 当成"源支持"的格式报上去：
        // 那样失败会挪到下游（建流时开编码器失败，或录制中每块都被"格式与 open() 不符"拒掉），
        // 而这条错误带着设备真实位深，用户据此能把设备改成 16/32 位再试。
        // 要真支持 24 位设备，正确做法是在源里把 3 字节符号扩展成 S32，不是在这层假装成 S32。
        case 24: return false;
        case 32: sampleFormat = media::WpsRecSampleFormat::S32; break;
        default: return false;
        }
    } else {
        return false;
    }

    media::WpsRecChannelLayout layout{};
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

} // namespace

/**
 * @brief 单线程独占的状态：COM 对象与设备缓冲信息。
 * @note 放在 Impl 里而不是类成员上，是为了让"这些指针只能在创建它的线程里被碰"
 *       在代码上一眼可见——IAudioClient 是套间绑定的，跨线程用会失败。
 *       采集与 prepare() 的试开各用各的实例，不会并发共享。
 */
struct WpsRecWasapiAudioSource::Impl {
    IMMDeviceEnumerator* enumerator{nullptr}; /**< 设备枚举器。 */
    IMMDevice* device{nullptr};               /**< 打开的设备。 */
    IAudioClient* client{nullptr};            /**< 音频客户端。 */
    IAudioCaptureClient* capture{nullptr};    /**< 取包口。 */
    WAVEFORMATEX* mixFormat{nullptr};         /**< 混音格式，CoTaskMemFree 释放。 */
    UINT32 bufferFrames{0};                   /**< 设备缓冲容量（采样帧）。 */
    std::size_t bytesPerFrame{0};             /**< 每个采样帧的字节数。 */
    bool comInitialized{false};               /**< 本线程是否调用过 CoInitializeEx。 */
};

WpsRecWasapiAudioSource::WpsRecWasapiAudioSource(WpsRecWasapiSourceOptions options)
    : m_impl(std::make_unique<Impl>())
    , m_options(std::move(options))
    , m_loopback(m_options.loopback)
{
}

WpsRecWasapiAudioSource::~WpsRecWasapiAudioSource()
{
    (void)stop();
}

WpsRecStatus WpsRecWasapiAudioSource::start(port::IWpsRecAudioFrameSink& sink)
{
    if (m_running.load(std::memory_order_acquire)) {
        return WpsRecStatus{WpsRecErrorCode::FailedPrecondition, "audio source is already running"};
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
        m_startStatus = WpsRecStatus{};
    }
    {
        std::lock_guard lock(m_stateMutex);
        m_lastError = WpsRecStatus{};
    }

    m_thread = std::thread(&WpsRecWasapiAudioSource::captureLoop, this);

    WpsRecStatus status;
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

WpsRecStatus WpsRecWasapiAudioSource::stop()
{
    m_stopRequested.store(true, std::memory_order_release);
    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_running.store(false, std::memory_order_release);
    m_sink = nullptr;
    return WpsRecStatus{};
}

media::WpsRecAudioFormat WpsRecWasapiAudioSource::format() const
{
    std::lock_guard lock(m_stateMutex);
    return m_format;
}

port::WpsRecAudioSourceCaps WpsRecWasapiAudioSource::capabilities() const noexcept
{
    // 不加锁：noexcept 函数里 lock 抛异常就是 terminate。三个字段分别是常量与原子量。
    port::WpsRecAudioSourceCaps caps;
    caps.isLoopback = m_loopback;
    caps.nativeSampleRate = m_nativeSampleRate.load(std::memory_order_relaxed);
    caps.nativeChannels = m_nativeChannels.load(std::memory_order_relaxed);
    caps.exclusiveModeRequired = false; // 共享模式，不抢占设备
    return caps;
}

std::string_view WpsRecWasapiAudioSource::sourceId() const noexcept
{
    return m_options.sourceId;
}

bool WpsRecWasapiAudioSource::running() const noexcept
{
    return m_running.load(std::memory_order_acquire);
}

std::int64_t WpsRecWasapiAudioSource::emittedFrames() const noexcept
{
    return m_emittedFrames.load(std::memory_order_relaxed);
}

WpsRecStatus WpsRecWasapiAudioSource::lastError() const
{
    std::lock_guard lock(m_stateMutex);
    return m_lastError;
}

WpsRecStatus WpsRecWasapiAudioSource::prepare()
{
    {
        std::lock_guard lock(m_stateMutex);
        // 幂等：已经准备过，或已经在采集（格式早已确定），都不该再碰设备。
        if (m_prepared || m_running.load(std::memory_order_acquire)) {
            return WpsRecStatus{};
        }
    }

    // COM 对象必须在创建它的线程里使用与释放，所以这次"试开"单独起一条临时线程：
    // 打开设备、读混音格式、立刻关闭，线程结束后结果才可见，与 start() 的采集线程不并发。
    media::WpsRecAudioFormat format{};
    WpsRecStatus status;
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
    return WpsRecStatus{};
}

WpsRecStatus WpsRecWasapiAudioSource::openDevice()
{
    media::WpsRecAudioFormat format{};
    const WpsRecStatus opened = openDeviceCore(*m_impl, /*startClient=*/true, format);
    if (!opened.ok()) {
        return opened;
    }

    {
        std::lock_guard lock(m_stateMutex);
        // prepare() 已经把格式报给调用方，封装器的流描述也按它写好了。真正启动时设备格式
        // 若变了（用户在设置里改了默认格式、换设备），静默按新格式采集只会产出与流描述
        // 不符的文件；这里明确拒绝，让调用方重新准备一次。
        if (m_prepared && format != m_format) {
            return WpsRecStatus{WpsRecErrorCode::NotSupported,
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
    return WpsRecStatus{};
}

WpsRecStatus WpsRecWasapiAudioSource::openDeviceCore(Impl& impl, bool startClient,
                                                     media::WpsRecAudioFormat& outFormat)
{
    // COM 在线程内初始化：IAudioClient 必须在本线程创建与使用。
    // RPC_E_CHANGED_MODE 表示本线程已经以另一种套间模型初始化过（例如宿主先调过），
    // 这种情况可以继续用，只是退出时不该 CoUninitialize。
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(comResult)) {
        impl.comInitialized = true;
    } else if (comResult != RPC_E_CHANGED_MODE) {
        return WpsRecStatus{mapHresult(comResult),
                            "CoInitializeEx failed: " + formatHresult(comResult)};
    }

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&impl.enumerator));
    if (FAILED(hr)) {
        return WpsRecStatus{mapHresult(hr),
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
        return WpsRecStatus{mapHresult(hr),
                            "no usable audio device for this direction: " + formatHresult(hr)};
    }

    hr = impl.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(&impl.client));
    if (FAILED(hr)) {
        return WpsRecStatus{mapHresult(hr),
                            "cannot activate the audio client: " + formatHresult(hr)};
    }

    hr = impl.client->GetMixFormat(&impl.mixFormat);
    if (FAILED(hr) || impl.mixFormat == nullptr) {
        return WpsRecStatus{mapHresult(hr),
                            "cannot read the device mix format: " + formatHresult(hr)};
    }

    media::WpsRecAudioFormat format{};
    if (!readFormat(*impl.mixFormat, format)) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "unsupported device mix format: " + std::to_string(impl.mixFormat->nSamplesPerSec)
                                + " Hz / " + std::to_string(impl.mixFormat->nChannels) + " ch / "
                                + std::to_string(impl.mixFormat->wBitsPerSample) + " bit"};
    }

    // 每次拷贝的字节数一律按 nBlockAlign 走，所以先确认它与"位深 × 通道"推出来的一致。
    // 24 位装在 32 位容器里这类格式，wBitsPerSample 报 24 而 nBlockAlign 按 4 字节算；
    // 继续按推算值拷贝，少的会错位、多的会越界读设备缓冲。对不上就明确拒绝。
    const std::size_t expectedBlockAlign = format.bytesPerFrame();
    if (static_cast<std::size_t>(impl.mixFormat->nBlockAlign) != expectedBlockAlign) {
        return WpsRecStatus{WpsRecErrorCode::NotSupported,
                            "device block align does not match its sample format: nBlockAlign="
                                + std::to_string(impl.mixFormat->nBlockAlign) + ", expected="
                                + std::to_string(expectedBlockAlign)};
    }
    impl.bytesPerFrame = expectedBlockAlign;

    const DWORD flags = m_options.loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    // 共享模式下 hnsBufferDuration 传 0 表示用设备默认周期；回环也走共享模式，
    // 独占模式会抢走其它程序的音频输出，录屏工具不该这么做。
    hr = impl.client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, impl.mixFormat, nullptr);
    if (FAILED(hr)) {
        return WpsRecStatus{mapHresult(hr),
                            "cannot initialize the audio client: " + formatHresult(hr)};
    }

    hr = impl.client->GetService(__uuidof(IAudioCaptureClient),
                                 reinterpret_cast<void**>(&impl.capture));
    if (FAILED(hr) || impl.capture == nullptr) {
        return WpsRecStatus{mapHresult(hr),
                            "cannot get the capture client: " + formatHresult(hr)};
    }

    if (FAILED(impl.client->GetBufferSize(&impl.bufferFrames))) {
        impl.bufferFrames = 0; // 取不到不影响采集；这个值目前只记录、没有代码读它
    }

    outFormat = format;

    if (!startClient) {
        return WpsRecStatus{}; // prepare() 只协商格式：不启动流，马上就会关闭设备
    }

    hr = impl.client->Start();
    if (FAILED(hr)) {
        return WpsRecStatus{mapHresult(hr),
                            "cannot start the audio client: " + formatHresult(hr)};
    }
    return WpsRecStatus{};
}

void WpsRecWasapiAudioSource::closeImpl(Impl& impl) noexcept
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

void WpsRecWasapiAudioSource::closeDevice() noexcept
{
    if (m_impl == nullptr) {
        return;
    }
    closeImpl(*m_impl);
}

void WpsRecWasapiAudioSource::captureLoop()
{
    const WpsRecStatus opened = openDevice();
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

    media::WpsRecAudioFormat format{};
    {
        std::lock_guard lock(m_stateMutex);
        format = m_format;
    }

    std::int64_t framesEmitted = 0; // 累计采样帧，同时是 pts 的唯一来源
    const auto pause = std::chrono::milliseconds{5};

    while (!m_stopRequested.load(std::memory_order_acquire)) {
        UINT32 pending = 0;
        HRESULT hr = m_impl->capture->GetNextPacketSize(&pending);
        if (FAILED(hr)) {
            std::lock_guard lock(m_stateMutex);
            m_lastError = WpsRecStatus{mapHresult(hr),
                                       "audio capture failed: " + formatHresult(hr)};
            break;
        }
        if (pending == 0) {
            // 轮询而不是事件驱动：回环流在部分驱动上不支持事件回调，
            // 5 ms 一次的空转开销远小于"某些机器上完全收不到数据"的代价。
            std::this_thread::sleep_for(pause);
            continue;
        }

        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        hr = m_impl->capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) {
            continue; // 竞态：刚查完就被取走了
        }
        if (FAILED(hr)) {
            std::lock_guard lock(m_stateMutex);
            m_lastError = WpsRecStatus{mapHresult(hr),
                                       "audio capture failed: " + formatHresult(hr)};
            break;
        }

        if (frames == 0) {
            // 0 帧的包不交出去：WpsRecAudioFrame::valid() 对 frameCount == 0 返回 false，
            // 下游会当成非法帧；它也推不动 pts。
            m_impl->capture->ReleaseBuffer(0);
            std::this_thread::sleep_for(pause); // 免得 GetNextPacketSize 一直报非零时空转
            continue;
        }

        const std::int64_t ptsNs =
            framesEmitted * 1'000'000'000LL / static_cast<std::int64_t>(format.sampleRate);

        std::shared_ptr<media::WpsRecFrameBuffer> buffer;
        try {
            const std::size_t bytes = static_cast<std::size_t>(frames) * m_impl->bytesPerFrame;
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
                // 静音包没有有效数据（指针甚至可能是空），但照样交付：
                // 丢掉它们会让音频时间轴出现空洞，音画从此对不上。
                // allocate() 已经把内存清零，这里不用再 memset。
                buffer = media::WpsRecFrameBuffer::allocate(bytes);
            } else {
                buffer = media::WpsRecFrameBuffer::allocateUninitialized(bytes);
                std::memcpy(buffer->data(), data, bytes);
            }
        } catch (...) {
            m_impl->capture->ReleaseBuffer(frames);
            std::lock_guard lock(m_stateMutex);
            m_lastError = WpsRecStatus{WpsRecErrorCode::Internal,
                                       "cannot allocate an audio frame buffer"};
            break;
        }
        m_impl->capture->ReleaseBuffer(frames);

        const media::WpsRecAudioFrame frame(format, media::WpsRecMediaTime{ptsNs}, buffer,
                                            static_cast<std::int64_t>(frames));
        const WpsRecStatus delivered = m_sink->onAudioFrame(frame);
        framesEmitted += static_cast<std::int64_t>(frames);
        m_emittedFrames.store(framesEmitted, std::memory_order_relaxed);
        if (!delivered.ok()) {
            std::lock_guard lock(m_stateMutex);
            m_lastError = delivered;
            break;
        }
    }

    closeDevice();
    m_running.store(false, std::memory_order_release);
}

} // namespace wpsrec::capture
