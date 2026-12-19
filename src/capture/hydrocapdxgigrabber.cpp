/**
 * @file hydrocapdxgigrabber.cpp
 * @brief DXGI Desktop Duplication 抓屏实现。
 */

#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "capture/hydrocapdxgigrabber.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace hydrocap::capture {
namespace {

using Microsoft::WRL::ComPtr;

/**
 * @brief 抓屏内部分段计时，仅 `HYDROCAP_PROFILE` 存在时启用。
 * @note 用来回答"每帧那 20 多毫秒花在哪一段"，不拿推测代替测量：
 *       GPU 拷贝 / Map 同步 / 逐行 memcpy / 保留上一帧 / 叠加层 各自累计。
 */
struct DxgiProfile {
    std::atomic<std::int64_t> copyNs{0};      /**< CopySubresourceRegion + CopyResource + Flush。 */
    std::atomic<std::int64_t> mapNs{0};       /**< Map 到拿到指针（GPU 同步点）。 */
    std::atomic<std::int64_t> allocNs{0};     /**< 帧缓冲分配。 */
    std::atomic<std::int64_t> memcpyNs{0};    /**< staging 到帧缓冲的逐行拷贝。 */
    std::atomic<std::int64_t> lastFrameNs{0}; /**< 给超时分支保留一份上一帧。 */
    std::atomic<std::int64_t> overlayNs{0};   /**< 光标/点击光圈叠加。 */
    std::atomic<std::int64_t> noPresent{0};   /**< 无桌面呈现且跳过读回的帧数。 */
    std::atomic<std::int64_t> frames{0};      /**< 完成读回的帧数。 */
};

DxgiProfile g_dxgiProfile;

bool dxgiProfileEnabled() noexcept
{
    static const bool enabled = std::getenv("HYDROCAP_PROFILE") != nullptr;
    return enabled;
}

std::int64_t elapsedNs(std::chrono::steady_clock::time_point from,
                       std::chrono::steady_clock::time_point to) noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
}

struct DxgiProfileFlusher {
    ~DxgiProfileFlusher()
    {
        if (!dxgiProfileEnabled()) {
            return;
        }
        const auto frames = g_dxgiProfile.frames.load();
        if (frames <= 0) {
            return;
        }
        const auto per = [frames](const std::atomic<std::int64_t>& value) {
            return value.load() / 1.0e6 / static_cast<double>(frames);
        };
        std::fprintf(stderr,
                     "[profile-dxgi] %lld 帧 | copy %.2f ms | map %.2f ms | alloc %.2f ms | "
                     "memcpy %.2f ms | lastFrame %.2f ms | overlay %.2f ms | 无呈现 %lld 次\n",
                     static_cast<long long>(frames), per(g_dxgiProfile.copyNs),
                     per(g_dxgiProfile.mapNs), per(g_dxgiProfile.allocNs),
                     per(g_dxgiProfile.memcpyNs), per(g_dxgiProfile.lastFrameNs),
                     per(g_dxgiProfile.overlayNs),
                     static_cast<long long>(g_dxgiProfile.noPresent.load()));
    }
};

[[maybe_unused]] const DxgiProfileFlusher g_dxgiProfileFlusher;

/**
 * @brief AcquireNextFrame 的等待上限。
 * @note 0 = 不等，立即返回。
 *
 * 早先这里是 8 ms，实测发现它是帧率的主要杀手：桌面静止时 `AcquireNextFrame`
 * 会一直阻塞到超时才返回，每帧白等 8 ms。320x180 小区域的 grab 因此从 0.013 ms
 * 变成 10.6 ms（上限从 7 万 fps 掉到 95 fps），60 fps 的 16.7 ms 预算直接吃掉一半。
 * 改成 0 后靠外层的 pacer 控制节拍，桌面没变化时由 `copyLastFrame` 复用上一帧。
 */
constexpr UINT g_acquireTimeoutMs = 0;

/**
 * @brief 首帧的 AcquireNextFrame 等待上限。
 * @note 与 g_acquireTimeoutMs 的取舍不同：首帧时"没有内容可复用"，必须真的等；
 *       有内容之后等就是在白烧帧预算，所以分成两个值。
 *       实测静止桌面下要 4~5 次（每次约 16 ms）才交出有内容的帧。
 */
constexpr UINT g_firstFrameTimeoutMs = 100;

/**
 * @brief 首帧等待窗口（毫秒）。
 * @note 实测静止桌面下 DDA 要到第 4~5 次 Acquire（约 90 ms）才交出有内容的帧。
 *       给到 500 ms 留足余量，同时保证预览 / 截图不会因为"死等"而卡住界面。
 */
constexpr int g_firstFrameWaitMs = 500;

/**
 * @brief 帧缓冲池的块数上限。
 * @note 池里每一块都是整屏大小（4K 下 23 MB），块数直接等于常驻内存：8 块约 190 MB。
 *       采集线程最多同时拿到"编码队列里在排的"+"上一帧复用"+"当前这一帧"，
 *       正常远小于 8；超过上限就退回每帧新分配，宁可慢也不无限吃内存。
 */
constexpr std::size_t g_poolLimit = 8;

/**
 * @brief 判断两个区域在抓屏语义上是否相同。
 * @return true 表示位置、尺寸都相同。
 * @note 必须比全部位置与尺寸字段，不能只比宽高：录副屏时区域尺寸可能与主屏相同、
 *       位置不同，只比宽高会让 prepare() 复用上一次的 duplication 与旧 x/y，
 *       于是永远抓旧位置（画面是错的，且不报错）。
 */
bool sameGrabRegion(const HydrocapGrabRegion& lhs, const HydrocapGrabRegion& rhs) noexcept
{
    return lhs.x == rhs.x && lhs.y == rhs.y && lhs.width == rhs.width
           && lhs.height == rhs.height;
}

/**
 * @brief 判断一次成功的 AcquireNextFrame 是否真的带了一张桌面图像。
 * @param[in] info 帧信息。
 * @return true 表示自上次 Acquire 以来桌面发生过呈现，纹理内容有效。
 * @note 判据是 `LastPresentTime`，不是"像素抽样是否全零"。后者分不清两件事：
 *         * 刚建好 duplication、桌面还没呈现过（纹理无效，可能是全零）；
 *         * 桌面上真的全黑（这是有效画面，必须照常收下）。
 *       按 `LastPresentTime == 0` 判断时，前者 ReleaseFrame 后继续等，后者立即收下。
 *       `AccumulatedFrames` 也不适合单独当判据：只有鼠标移动时它同样为 0，而桌面
 *       图像没变、纹理内容不可依赖。指针位置由我们自己的 `drawCursor` 从
 *       `GetCursorInfo` 画；"只有指针动了"的帧在已经拿到过桌面图之后仍要读回纹理
 *       重画光标（见 grab 里的说明），否则静止桌面上光标会冻住。
 */
bool hasDesktopImage(const DXGI_OUTDUPL_FRAME_INFO& info) noexcept
{
    return info.LastPresentTime.QuadPart != 0;
}

/**
 * @brief 把 `DuplicateOutput` 的失败翻译成一句能指导用户怎么办的说明。
 * @param[in] hr `DuplicateOutput` 返回的 HRESULT。
 * @return 分类后的状态。
 *
 * @note 这里原来把所有失败都写成"远程桌面或受保护内容不支持 DDA"，实测把三种完全
 *       不同的情况混成了一个：用户看到这句话只会去查远程桌面，而真正的原因常常是
 *       "OBS 已经占着这块屏"。三种情况的处置方式互不相同，必须分开：
 *         * `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`：**有别人在用**。全系统同时最多允许
 *           4 个进程持有同一块屏的复制接口，且一个进程对同一块屏只能有一个。关掉别的
 *           录屏/会议/串流软件，或者换 WGC / GDI 都能立刻解决。
 *         * `E_ACCESSDENIED`：当前桌面不允许复制（安全桌面、锁屏、部分受保护内容）。
 *           这个换后端也绕不过去，只能等桌面回到用户可交互状态。
 *         * `DXGI_ERROR_UNSUPPORTED`：这块屏本身给不了复制接口（8 位色桌面、非 DWM
 *           合成模式、虚拟机里的伪显示器）。这台机器上 DDA 不可用。
 *       未知 HRESULT 也保留原始码并列出靠后的兜底选项，避免"报了个看不懂的错"。
 */
HydrocapStatus describeDuplicateOutputFailure(HRESULT hr)
{
    char code[11];
    std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(hr));
    if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
        // 这一条不是"环境不支持"，而是"此刻被占着"：过一会儿或换个后端就能录。
        return {HydrocapErrorCode::DeviceBusy,
                "这块屏幕的桌面复制接口已经被别的程序占满了（系统同时最多允许 4 个进程"
                "复制同一块屏）。关掉正在录屏/开会/串流的软件后重试，"
                "或改用 --backend wgc、--backend gdi。"};
    }
    if (hr == E_ACCESSDENIED) {
        return {HydrocapErrorCode::PermissionDenied,
                "当前桌面不允许桌面复制（锁屏、安全桌面或受保护内容）。"
                "解锁并回到普通桌面后再试，或改用 --backend wgc。"};
    }
    if (hr == DXGI_ERROR_UNSUPPORTED) {
        return {HydrocapErrorCode::NotSupported,
                "当前显示模式不支持桌面复制（8 位色桌面、已关闭 DWM 合成，"
                "或虚拟机提供的伪显示器）。改用 --backend wgc 或 --backend gdi。"};
    }
    if (hr == DXGI_ERROR_SESSION_DISCONNECTED) {
        return {HydrocapErrorCode::DeviceUnavailable,
                "远程桌面会话已断开，桌面复制随之失效。重新连上后重试。"};
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        return {HydrocapErrorCode::DeviceUnavailable,
                std::string("显卡设备已重置或被移除（") + code + "），桌面复制接口失效。"};
    }
    return {HydrocapErrorCode::DeviceUnavailable,
            std::string("创建 DXGI 桌面复制接口失败（") + code + "）。"};
}

/**
 * @brief 某块屏以及它挂在哪个适配器上。
 */
struct OutputPick {
    ComPtr<IDXGIAdapter1> adapter; /**< 这块屏所属的适配器。 */
    ComPtr<IDXGIOutput> output;    /**< 这块屏。 */
    RECT rect{};                   /**< 它在虚拟桌面里的坐标。 */
    [[nodiscard]] bool valid() const noexcept { return adapter != nullptr && output != nullptr; }
};

/**
 * @brief 找出包围指定虚拟桌面坐标点的那块屏，**连同它所属的适配器**。
 * @param[in] screenX 虚拟桌面坐标 X。
 * @param[in] screenY 虚拟桌面坐标 Y。
 * @return 找不到时返回无效的 OutputPick。
 *
 * @note 为什么非要一起把适配器找出来：原实现用 `D3D11CreateDevice(nullptr, ...)`
 *       建"默认适配器"的设备，然后在该设备的适配器上枚举 output。双显卡机器上
 *       默认适配器未必就是目标显示器所属的那块 GPU；跨适配器时
 *       `DuplicateOutput` 与 `AcquireNextFrame` 都可能"成功"，交出来的却是全零纹理，
 *       而 `LastPresentTime` 也非零（见 hasDesktopImage 的说明）——这条路径没有任何
 *       一处能把它识别出来。必须先按用户要录的那块屏反查适配器，再用它建设备。
 * @note 这条是**按规格修正**，不是本机复现出来的：本机四后端实测 DXGI 画面正常。
 *       依赖的是 DXGI 的规则——一个 output 只能由该 output 所属适配器上的设备复制
 *       （`IDXGIOutput1::DuplicateOutput` 要求 pDevice 属于本 output 的适配器），
 *       跨适配器的结果不在契约内。所以不再赌"默认适配器恰好对"。
 */
OutputPick pickOutputForPoint(std::int32_t screenX, std::int32_t screenY) noexcept
{
    OutputPick pick;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), &factory)) || factory == nullptr) {
        return pick;
    }
    for (UINT adapterIndex = 0;; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(adapterIndex, &adapter) == DXGI_ERROR_NOT_FOUND
            || adapter == nullptr) {
            break;
        }
        for (UINT outputIndex = 0;; ++outputIndex) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(outputIndex, &output) == DXGI_ERROR_NOT_FOUND
                || output == nullptr) {
                break;
            }
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc))) {
                continue;
            }
            const RECT& rect = desc.DesktopCoordinates;
            if (screenX >= rect.left && screenX < rect.right && screenY >= rect.top
                && screenY < rect.bottom) {
                pick.adapter = adapter;
                pick.output = output;
                pick.rect = rect;
                return pick;
            }
        }
    }
    return pick;
}

/**
 * @brief DDA 抓屏后端实现。
 */
class HydrocapDxgiScreenGrabber final : public HydrocapScreenGrabber {
public:
    ~HydrocapDxgiScreenGrabber() override { release(); }

    [[nodiscard]] std::string_view backendId() const noexcept override { return "ddi"; }

    [[nodiscard]] bool accelerated() const noexcept override { return true; }

    /**
     * @brief DDA 后端会把点击高亮画进帧里。
     * @return 恒为 true。
     * @note 必须如实返回：采集源靠这个决定要不要给区域挂热点表。漏掉它的话采集源
     *       不挂表，用户勾了"点击光圈"却一个圈都看不到——实测就是这么失效的。
     */
    [[nodiscard]] bool drawsClickHighlight() const noexcept override { return true; }

    HydrocapStatus prepare(const HydrocapGrabRegion& region) override
    {
        if (!region.valid()) {
            return {HydrocapErrorCode::InvalidArgument, "抓屏区域宽高必须为正"};
        }
        // 区域完全没变才复用设备与纹理：重建 D3D11 设备的代价是几十到几百毫秒。
        // 比较含 x/y（见 sameGrabRegion）。
        if (m_duplication != nullptr && sameGrabRegion(m_region, region)) {
            // 位置尺寸没变，但覆盖层设置可能变过：只更新这些非资源字段。
            m_region.drawCursor = region.drawCursor;
            m_region.clickHighlight = region.clickHighlight;
            m_region.clickHotspot = region.clickHotspot;
            return {};
        }
        release();
        m_region = region;
        m_needRecreate = false;
        m_nextRecreateAttempt = {};
        m_lastRecreateError = {};

        // 先按区域中心点定下"录哪块屏"，再用那块屏所属的适配器建设备。
        // 顺序不能反：设备建在默认适配器上的话，双显卡机器会拿到全零纹理。
        const OutputPick pick = pickOutputForPoint(m_region.x + m_region.width / 2,
                                                   m_region.y + m_region.height / 2);
        if (!pick.valid()) {
            return {HydrocapErrorCode::DeviceUnavailable,
                    "采集区域不在任何显示器上。检查 --device 指定的显示器是否还在使用。"};
        }
        m_pickedOutput = pick.output;
        m_outputOriginX = pick.rect.left;
        m_outputOriginY = pick.rect.top;

        const HydrocapStatus status = createDevice(pick.adapter.Get());
        if (!status.ok()) {
            return status;
        }
        return createDuplication();
    }

    HydrocapStatus grab(const HydrocapGrabRegion& region, HydrocapGrabResult& result) override
    {
        result = HydrocapGrabResult{};
        if (m_needRecreate || m_duplication == nullptr) {
            // 桌面切换（开始菜单、游戏全屏/最小化、分辨率变化、RDP）会让复制接口失效，
            // 重建也可能短暂失败。有上一帧就先顶上，不要在这里把正在录的会话判死。
            if (!recreateDuplicationThrottled()) {
                if (m_lastCompleted != nullptr) {
                    return copyLastFrame(result);
                }
                return m_lastRecreateError.ok()
                    ? HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "DDA 后端未 prepare"}
                    : m_lastRecreateError;
            }
        }
        if (!sameGrabRegion(region, m_region)) {
            m_region.drawCursor = region.drawCursor;
            m_region.clickHighlight = region.clickHighlight;
            m_region.clickHotspot = region.clickHotspot;
        }

        // 第一次 AcquireNextFrame 成功**不代表**拿到了桌面图像：刚 DuplicateOutput
        // 之后、桌面还没产生过呈现时，它照样返回 S_OK，但 `LastPresentTime` 为 0，
        // 纹理内容未定义（实测为全零）。
        //
        // 判据必须看 `LastPresentTime`（见 hasDesktopImage），不能看像素抽样：
        //   * 没呈现过 → ReleaseFrame 后继续等（首帧窗口 g_firstFrameWaitMs）；
        //   * 桌面真的全黑 → 这是有效画面，立即收下（旧实现靠抽样会把黑桌面
        //     误判成"空首帧"，白等 500 ms 且不敢置 m_hasFullFrame）。
        //
        // 窗口耗尽是合法结局（长时间无呈现、或桌面本来就全黑）：交一张全零帧，
        // 不能报错——否则这种桌面上录制永远起不来。这张黑帧不记为 m_lastCompleted，
        // 下一次 grab 还会重新等一张真正呈现过的图。
        const auto firstFrameDeadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(g_firstFrameWaitMs);
        for (;;) {
            DXGI_OUTDUPL_FRAME_INFO frameInfo{};
            ComPtr<IDXGIResource> desktopResource;
            // 首帧用较长的等待：静止桌面下 DDA 只有在桌面真正变化时才交出内容，
            // 超时 0 会让它在窗口内疯狂空转却永远拿不到第一帧（实测全零）。
            // 拿到第一帧之后改用 0：那时已有内容可复用，再阻塞等就是在白烧帧预算。
            // 重建 duplication 之后 m_hasFullFrame 会被清掉，但只要 m_lastCompleted 还在，
            // 就仍可复用旧帧，不必重新等 100 ms——否则开始菜单开着时采集线程会被拖慢。
            const UINT waitMs = (m_hasFullFrame || m_lastCompleted != nullptr)
                ? g_acquireTimeoutMs
                : g_firstFrameTimeoutMs;
            const HRESULT acquired =
                m_duplication->AcquireNextFrame(waitMs, &frameInfo, &desktopResource);
            if (acquired == DXGI_ERROR_WAIT_TIMEOUT) {
                // 有上一帧就复用它：桌面没变化，这一拍画面就是上一帧。
                if (m_lastCompleted != nullptr) {
                    return copyLastFrame(result);
                }
                // 还没有任何帧可复用（刚开始采集）：继续等，直到首帧窗口耗尽。
                // 注意不能在这里直接报错——实测静止桌面下 DDA 要 4~5 次 Acquire
                // （约 90 ms）才交出有内容的帧，早返回就是"预览黑屏"。
                if (std::chrono::steady_clock::now() >= firstFrameDeadline) {
                    return {HydrocapErrorCode::FailedPrecondition,
                            "DDA 在等待窗口内没有交出任何帧"};
                }
                continue;
            }
            if (acquired == DXGI_ERROR_ACCESS_LOST) {
                // 切到 RDP、分辨率变化、进入受保护内容、开始菜单/游戏最小化：重建复制接口。
                // 重建失败时保留上一帧，500 ms 后再试；用户此时点停止也能正常收尾。
                m_needRecreate = true;
                m_nextRecreateAttempt = std::chrono::steady_clock::now();
                if (recreateDuplicationThrottled()) {
                    return copyLastFrame(result);
                }
                if (m_lastCompleted != nullptr) {
                    return copyLastFrame(result);
                }
                return m_lastRecreateError;
            }
            if (FAILED(acquired)) {
                // 同样是桌面切换的常见返回值（会话切换/受保护内容/显示模式变化）。
                // 有上一帧就冻住画面等桌面回来；没有上一帧才报错。
                m_needRecreate = true;
                m_nextRecreateAttempt = std::chrono::steady_clock::now();
                if (recreateDuplicationThrottled()) {
                    return copyLastFrame(result);
                }
                if (m_lastCompleted != nullptr) {
                    return copyLastFrame(result);
                }
                return {HydrocapErrorCode::DeviceUnavailable, "AcquireNextFrame 失败"};
            }

            // 成功 Acquire 但没有桌面呈现。
            //
            // **首帧阶段**：纹理可能是全零/未定义，必须 ReleaseFrame 后继续等。
            // **已经拿到过有效桌面之后**：DDA 不把光标画进纹理，纹理仍是上一张干净
            // 桌面；指针动过（LastMouseUpdateTime != 0）时要照常读回、再用当前
            // GetCursorInfo 重画光标——否则静止桌面上光标会冻在上一位置，而鼠标
            // 移动通常只产生"指针更新"，不会产生桌面呈现。什么都没动时直接复用
            // 上一帧，省一次全屏读回。
            if (!hasDesktopImage(frameInfo)) {
                const bool pointerMoved = frameInfo.LastMouseUpdateTime.QuadPart != 0;
                if (!m_hasFullFrame || !pointerMoved) {
                    if (dxgiProfileEnabled()) {
                        g_dxgiProfile.noPresent.fetch_add(1);
                    }
                    (void)m_duplication->ReleaseFrame();
                    if (m_lastCompleted != nullptr) {
                        return copyLastFrame(result);
                    }
                    if (std::chrono::steady_clock::now() >= firstFrameDeadline) {
                        return makeEmptyFrame(result);
                    }
                    continue;
                }
                // 指针动过：落到下面的 extractRegion，用当前光标位置重画。
            }

            ComPtr<ID3D11Texture2D> acquiredTexture;
            const HRESULT asTexture = desktopResource.As(&acquiredTexture);
            if (FAILED(asTexture) || acquiredTexture == nullptr) {
                (void)m_duplication->ReleaseFrame();
                return {HydrocapErrorCode::DeviceUnavailable, "取不到桌面纹理"};
            }

            const HydrocapStatus copied = extractRegion(acquiredTexture.Get(), result);
            (void)m_duplication->ReleaseFrame();
            if (!copied.ok()) {
                return copied;
            }
            m_hasFullFrame = true;
            return {};
        }
    }

    void release() noexcept override
    {
        m_lastCompleted.reset();
        m_pool.clear();
        m_staging.Reset();
        m_regionTexture.Reset();
        m_duplication.Reset();
        m_pickedOutput.Reset();
        m_context.Reset();
        m_device.Reset();
        m_region = HydrocapGrabRegion{};
        m_outputOriginX = 0;
        m_outputOriginY = 0;
        m_hasFullFrame = false;
        m_needRecreate = false;
        m_nextRecreateAttempt = {};
        m_lastRecreateError = {};
    }

private:
    /**
     * @brief 重建 duplication，失败时最多每 500 ms 再试一次。
     * @return true 表示这次重建成功。
     * @note 开始菜单、游戏全屏/最小化、RDP 切换时 `DuplicateOutput` 会短暂失败；
     *       如果每帧都重建，既慢又刷日志。节流后由 `grab` 用上一帧顶住。
     */
    [[nodiscard]] bool recreateDuplicationThrottled()
    {
        const auto now = std::chrono::steady_clock::now();
        if (now < m_nextRecreateAttempt) {
            return false;
        }
        m_nextRecreateAttempt = now + std::chrono::milliseconds(500);
        m_needRecreate = false;
        m_lastRecreateError = createDuplication();
        if (!m_lastRecreateError.ok()) {
            m_needRecreate = true;
            return false;
        }
        return true;
    }

    /**
     * @brief 建 D3D11 设备。
     * @param[in] adapter 设备要建在哪块适配器上；nullptr 表示用系统默认适配器。
     * @return 成功返回空状态。
     *
     * @note `adapter` 非空时驱动类型**必须**写 `D3D_DRIVER_TYPE_UNKNOWN`：D3D11 规定
     *       显式指定适配器时只能配这个值，传 HARDWARE 会直接 E_INVALIDARG。原来固定传
     *       nullptr + HARDWARE，等于永远建在默认适配器上——双显卡机器上默认常是核显，
     *       而桌面由独显呈现，于是拿到全零纹理（"DXGI 录出来全黑"的真正来源）。
     *       只有在完全不知道用哪块适配器时才退 WARP 软件设备；指定了适配器就不再退，
     *       因为 WARP 设备根本不支持 Desktop Duplication，退过去只会把错误推后。
     */
    HydrocapStatus createDevice(IDXGIAdapter* adapter)
    {
        // BGRA 支持必须显式要求：DDA 给的纹理是 DXGI_FORMAT_B8G8R8A8_UNORM，
        // 不声明这个标志时驱动可能拒绝创建。
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        D3D_FEATURE_LEVEL obtained{};
        const D3D_DRIVER_TYPE driverType =
            adapter != nullptr ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
        HRESULT hr = D3D11CreateDevice(adapter, driverType, nullptr, flags, levels,
                                       static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                       &m_device, &obtained, &m_context);
        if (FAILED(hr) && adapter == nullptr) {
            // 硬件设备建不出来时退到 WARP（软件光栅化）：虚拟机里常见。
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                   &m_device, &obtained, &m_context);
        }
        if (FAILED(hr) || m_device == nullptr) {
            return {HydrocapErrorCode::DeviceUnavailable,
                    "无法在这块显示器所属的显卡上创建 D3D11 设备（驱动不完整或缺少 WDDM 支持？）"};
        }
        return {};
    }

    /**
     * @brief 建输出复制接口，选的是**区域所在的那块屏**。
     * @return 成功返回空状态。
     * @note 不能直接 `EnumOutputs(0)`：桌面坐标以主屏左上角为原点，录副屏时区域的 x
     *       是 3072 这种值，而 output 0 的纹理只覆盖主屏，拿它去
     *       CopySubresourceRegion 会越界（DXGI 失败或给黑图）。
     *       这里用 prepare() 里已经按区域中心点挑好的那块 output。
     */
    HydrocapStatus createDuplication()
    {
        m_duplication.Reset();
        // 换了 output 就要重新等一张有内容的帧（新 output 同样先给空首帧）。
        m_hasFullFrame = false;

        if (m_pickedOutput == nullptr) {
            return {HydrocapErrorCode::DeviceUnavailable, "DDA 后端未 prepare"};
        }
        ComPtr<IDXGIOutput1> chosen;
        if (FAILED(m_pickedOutput.As(&chosen)) || chosen == nullptr) {
            return {HydrocapErrorCode::NotSupported,
                    "这块显示器不提供桌面复制接口（DXGI 1.2 输出不可用）。"
                    "改用 --backend wgc 或 --backend gdi。"};
        }

        const HRESULT hr = chosen->DuplicateOutput(m_device.Get(), &m_duplication);
        if (FAILED(hr)) {
            return describeDuplicateOutputFailure(hr);
        }
        return {};
    }

    /**
     * @brief 从桌面纹理里取出目标矩形，直接写进调用方的帧缓冲。
     * @param[in]  desktop 桌面纹理（坐标以本 output 左上角为原点）。
     * @param[out] result  抓屏结果。
     * @return 成功返回空状态。
     *
     * @note 当前实现只有一条路径：`CopySubresourceRegion` 按区域裁剪，读回区域大小，
     *       缩放留给下游的 CPU 缩放器。
     * @note 这里曾经描述过一条"输出小于区域就走 GPU 缩放"的第二路径，并提到
     *       `HydrocapDxgiScaler`——**那个类在代码里从未存在**，是注释写于设想阶段、
     *       实现只做了裁剪之后没有同步删掉。现在按实际代码重写。
     * @note 为什么没做 GPU 缩放，见下面"只裁不缩"那段注释里的实测数据：收益取决于
     *       "区域比目标大多少"，整屏录 1080p 只有 6%，而区域 1440p 录 720p 能到 73%。
     *       要做也该按这个条件决定，而不是无条件做或无条件不做。
     */
    HydrocapStatus extractRegion(ID3D11Texture2D* desktop, HydrocapGrabResult& result)
    {
        if (m_regionTexture == nullptr) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = static_cast<UINT>(m_region.width);
            desc.Height = static_cast<UINT>(m_region.height);
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = 0;
            // 这里**不能**带 CPU_ACCESS：DEFAULT 用途的纹理不允许 CPU 访问，带上会被
            // CreateTexture2D 拒掉。读回走下面那张 STAGING 纹理（CopyResource 过去再 Map）。
            desc.CPUAccessFlags = 0;
            if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_regionTexture))) {
                return {HydrocapErrorCode::Internal, "创建区域纹理失败"};
            }

            D3D11_TEXTURE2D_DESC stagingDesc = desc;
            stagingDesc.Usage = D3D11_USAGE_STAGING;
            stagingDesc.BindFlags = 0;
            stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(m_device->CreateTexture2D(&stagingDesc, nullptr, &m_staging))) {
                return {HydrocapErrorCode::Internal, "创建读回纹理失败"};
            }
        }

        // 区域是虚拟桌面坐标，纹理是 output 局部坐标，先换算。
        // 不做这一步时录副屏会把 x=3072 直接当纹理坐标用，越界后拿到黑图。
        const std::int32_t localX = m_region.x - m_outputOriginX;
        const std::int32_t localY = m_region.y - m_outputOriginY;

        // 只裁不缩。
        //
        // 这里曾经写着"接过 GPU 缩放，实测 `Map(staging)` 会永久阻塞，这是 DDA 与
        // 同 device 渲染共用上下文时的驱动层冲突，不要再试"。**这条结论站不住**，
        // 用五组独立探针重测过（Intel Arc 核显 + 真实 DDA 会话，见下）：
        //   * 纯 D3D11 渲染缩放到 320x180 后 Map：0.8 ms（硬件）/ 2.1 ms（WARP）；
        //   * 真实 DDA 会话内、源纹理就是 AcquireNextFrame 那帧、渲染缩放后 Map：
        //     30/30 帧成功，平均 2~6 ms，一次都没挂；先 ReleaseFrame 再 Map 更快；
        //   * 开 D3D11 调试层直接给 duplication 纹理建 SRV 采样（超出契约的用法）：
        //     20/20 帧通过，无验证错误，Map 5.7 ms；
        //   * 生产路径整屏录 1080p：Map 平均 8.8~9.6 ms，45/45 帧完成。
        // 当年那次挂死没能复现，也没留下可复现的最小用例；把它当成"这条实现路线不可行"
        // 的依据是不成立的——多半是当时的某个具体写法或环境问题（驱动、跨适配器设备、
        // 未 ReleaseFrame 就长时间持有等），而不是 GPU 缩放本身。
        //
        // 真正该不该做 GPU 缩放，取决于"区域比目标大多少"，实测（同机，45~60 帧平均）：
        //   区域 1920x1080 → 1280x720 ：4.22 → 1.72 ms/帧，省 59%
        //   区域 2560x1440 → 1280x720 ：6.97 → 1.87 ms/帧，省 73%
        //   区域 1920x1080 → 1920x1080：3.90 → 3.81 ms/帧，持平（没有缩放可做）
        //   区域 320x180   → 320x180   ：0.38 → 0.43 ms/帧，反而慢 13%
        //   整屏 3072x1728 → 1920x1080：10.38 → 9.79 ms/帧，只省 6%
        // 也就是说：**视频尺寸明显小于采集区域时才值得**，整屏录 1080p 这种
        // "区域≈目标"的场景收益很小，而它还要多一次 RenderTarget 往返和额外的
        // 纹理与状态管理。当前不做是合理选择，但理由是这个成本收益，不是"Map 会挂"。
        //
        // 另一个更该省的环节在别处：现状读回整屏后，下游 CPU `sws_scale`
        // 还要 9.68 ms/帧（HYDROCAP_PROFILE=1 实测，3072x1728 → 1920x1080）。
        // 真要压帧耗时，先看那里比先搬 GPU 缩放划算。
        const D3D11_BOX box{
            static_cast<UINT>(localX), static_cast<UINT>(localY), 0,
            static_cast<UINT>(localX + m_region.width),
            static_cast<UINT>(localY + m_region.height), 1};
        const bool profiling = dxgiProfileEnabled();
        auto stageStart = std::chrono::steady_clock::now();
        m_context->CopySubresourceRegion(m_regionTexture.Get(), 0, 0, 0, 0, desktop, 0, &box);
        m_context->CopyResource(m_staging.Get(), m_regionTexture.Get());
        // Flush 不能省：命令还在 D3D 批处理队列里，Map 前的同步要等它提交。
        m_context->Flush();
        if (profiling) {
            g_dxgiProfile.copyNs.fetch_add(elapsedNs(stageStart, std::chrono::steady_clock::now()));
        }
        stageStart = std::chrono::steady_clock::now();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(m_context->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
            return {HydrocapErrorCode::Internal, "Map 读回纹理失败"};
        }
        if (profiling) {
            g_dxgiProfile.mapNs.fetch_add(elapsedNs(stageStart, std::chrono::steady_clock::now()));
            stageStart = std::chrono::steady_clock::now();
        }
        const std::size_t rowBytes = static_cast<std::size_t>(m_region.width) * 4U;
        const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(m_region.height);
        // 直接写进交出去的帧缓冲，不经中转（省一次全屏拷贝）。
        auto buffer = acquireBuffer(totalBytes);
        if (profiling) {
            g_dxgiProfile.allocNs.fetch_add(elapsedNs(stageStart, std::chrono::steady_clock::now()));
            stageStart = std::chrono::steady_clock::now();
        }
        if (buffer == nullptr || buffer->data() == nullptr) {
            m_context->Unmap(m_staging.Get(), 0);
            return {HydrocapErrorCode::Internal, "帧缓冲分配失败"};
        }
        // GPU 的行跨度可能大于 width*4（对齐填充），必须逐行拷。
        const auto* source = static_cast<const std::uint8_t*>(mapped.pData);
        for (std::int32_t row = 0; row < m_region.height; ++row) {
            std::memcpy(buffer->data() + static_cast<std::size_t>(row) * rowBytes,
                        source + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
        }
        m_context->Unmap(m_staging.Get(), 0);
        if (profiling) {
            g_dxgiProfile.memcpyNs.fetch_add(
                elapsedNs(stageStart, std::chrono::steady_clock::now()));
            stageStart = std::chrono::steady_clock::now();
        }

        paintOverlays(m_region, m_region.width, m_region.height, buffer->data(), rowBytes);
        // 叠加层画完之后才是可以复用给下一帧的最终像素，所以在这里记下这一帧。
        m_lastCompleted = buffer;
        if (profiling) {
            g_dxgiProfile.overlayNs.fetch_add(
                elapsedNs(stageStart, std::chrono::steady_clock::now()));
            g_dxgiProfile.frames.fetch_add(1);
        }

        result.buffer = std::move(buffer);
        result.stride = static_cast<std::ptrdiff_t>(rowBytes);
        return {};
    }

    /**
     * @brief 在已拷好的像素上叠光标与点击光圈。
     * @param[in] region 抓屏区域。
     * @param[in,out] pixels BGRA 像素，就地修改。
     * @param[in] rowBytes 每行字节数。
     */
    void paintOverlays(const HydrocapGrabRegion& region, std::int32_t outWidth,
                       std::int32_t outHeight, std::uint8_t* pixels, std::size_t rowBytes)
    {
        if (region.drawCursor) {
            // 光标就地画进 pixels：只动包围盒那一小块，画完不需要再往回拷。
            (void)drawCursor(region, outWidth, outHeight, pixels, rowBytes);
        }

        // 点击光圈：与 GDI 后端同一套渲染器，保证两条路径画出来的圈一致。
        if (region.hasClickHighlight() && region.clickHotspot != nullptr) {
            const std::int64_t nowMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            (void)HydrocapClickHighlightRenderer::draw(
                region.clickHighlight, region.clickHotspot->snapshot(), nowMs, region, pixels,
                static_cast<std::ptrdiff_t>(rowBytes), outWidth, outHeight);
            for (const HydrocapClickHighlightStyle& extra : region.extraClickHighlights) {
                if (extra.enabled) {
                    (void)HydrocapClickHighlightRenderer::draw(
                        extra, region.clickHotspot->snapshot(), nowMs, region, pixels,
                        static_cast<std::ptrdiff_t>(rowBytes), outWidth, outHeight);
                }
            }
        }
    }

    /**
     * @brief 取一块可写的帧缓冲，优先复用下游已经交还的那块。
     * @param[in] bytes 需要的字节数。
     * @return 帧缓冲；分配失败时为 nullptr。
     */
    std::shared_ptr<media::HydrocapFrameBuffer> acquireBuffer(std::size_t bytes)
    {
        for (const auto& candidate : m_pool) {
            if (candidate != nullptr && candidate.use_count() == 1 && candidate->size() >= bytes) {
                return candidate;
            }
        }
        auto fresh = media::HydrocapFrameBuffer::allocateUninitialized(bytes);
        if (fresh != nullptr && m_pool.size() < g_poolLimit) {
            m_pool.push_back(fresh);
        }
        return fresh;
    }

    /**
     * @brief 没有新帧时，把上一帧内容再交一次。
     * @param[out] result 抓屏结果。
     * @return 成功返回空状态；从未抓到过帧时返回 FailedPrecondition。
     */
    HydrocapStatus copyLastFrame(HydrocapGrabResult& result)
    {
        if (m_lastCompleted == nullptr) {
            return {HydrocapErrorCode::FailedPrecondition, "DDA 尚未取到任何帧"};
        }
        // 行跨度必须按**这块缓冲实际的宽度**算，也就是区域宽（extractRegion 是按区域宽
        // 逐行拷进来的）。
        //
        // 不能用 resolvedOutputSize()：那只在后端真的做了抓取阶段缩小时才成立，而本后端
        // 的 extractRegion 只裁不缩（见那里的说明），区域是 1920x1080、目标 1280x720 时
        // 它仍会交出 1920x1080 的像素。早先按目标宽算 stride，下游拿 1280*4 去读 1920 宽的
        // 数据，每行错开 640 像素，整幅画面斜切错乱——桌面静止（DDA 返回超时、走这条复用
        // 路径）时每一帧都花，画面一动就恢复，看起来就是"闪花屏"。
        result.stride = static_cast<std::ptrdiff_t>(m_region.width) * 4;
        result.buffer = m_lastCompleted;
        return {};
    }

    /**
     * @brief 造一张全零帧：首帧窗口内始终没有桌面呈现时用它交差。
     * @param[out] result 抓屏结果。
     * @return 成功返回空状态。
     * @note 不去读 Acquire 拿到的纹理：`LastPresentTime == 0` 时那块纹理内容未定义
     *       （实测全零），读它只是碰运气。这里直接分配一块清零的缓冲，叠加层照常画
     *       （全黑桌面上至少还能看到光标）。
     *       **不记 m_lastCompleted、不置 m_hasFullFrame**：它不代表桌面内容，
     *       下一次 grab 还要继续等一张真正呈现过的帧。
     */
    HydrocapStatus makeEmptyFrame(HydrocapGrabResult& result)
    {
        const std::size_t rowBytes = static_cast<std::size_t>(m_region.width) * 4U;
        const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(m_region.height);
        auto buffer = media::HydrocapFrameBuffer::allocate(totalBytes);
        if (buffer == nullptr || buffer->data() == nullptr) {
            return {HydrocapErrorCode::Internal, "帧缓冲分配失败"};
        }
        paintOverlays(m_region, m_region.width, m_region.height, buffer->data(), rowBytes);
        result.buffer = std::move(buffer);
        result.stride = static_cast<std::ptrdiff_t>(rowBytes);
        return {};
    }

    /**
     * @brief 把鼠标指针就地画进给定的像素缓冲。
     * @param[in]     region   抓屏区域，用于把屏幕坐标换算成区域坐标。
     * @param[in]     pixels   可写的 BGRA 像素。
     * @param[in]     rowBytes 每行字节数。
     * @return 实际被改动的矩形；没有改动时返回空矩形（left >= right）。
     * @note 只处理光标包围盒那一小块，不是整幅画面。
     *       早期版本把整帧 memcpy 进 GDI 画布、画完再 memcpy 回来：3072x1920 单帧
     *       23 MB × 2 次 = 46 MB 流量/帧，加上 GdiFlush 的同步，实测把采集节拍
     *       拖到 66 ms/帧（帧率硬顶 15）。光标只有几十像素见方，按包围盒处理
     *       数据量小三个数量级。
     */
    RECT drawCursor(const HydrocapGrabRegion& region, std::int32_t outWidth, std::int32_t outHeight,
                    std::uint8_t* pixels, std::size_t rowBytes)
    {
        const RECT empty{0, 0, 0, 0};
        CURSORINFO cursor{};
        cursor.cbSize = sizeof(cursor);
        if (GetCursorInfo(&cursor) == FALSE || (cursor.flags & CURSOR_SHOWING) == 0) {
            return empty;
        }

        // 光标图标尺寸。先取真实尺寸再算包围盒，不能假定 32x32：
        // 大号光标方案（无障碍设置里常见）是 48 或 64 像素。
        ICONINFO iconInfo{};
        int iconWidth = 32;
        int iconHeight = 32;
        if (GetIconInfo(cursor.hCursor, &iconInfo) != FALSE) {
            BITMAP bitmapInfo{};
            if (iconInfo.hbmColor != nullptr
                && GetObject(iconInfo.hbmColor, sizeof(bitmapInfo), &bitmapInfo) != 0) {
                iconWidth = bitmapInfo.bmWidth;
                iconHeight = bitmapInfo.bmHeight;
            }
            if (iconInfo.hbmMask != nullptr) {
                DeleteObject(iconInfo.hbmMask);
            }
            if (iconInfo.hbmColor != nullptr) {
                DeleteObject(iconInfo.hbmColor);
            }
        }

        // 屏幕坐标 → 输出画面坐标。
        //
        // 两条路径的换算不同，必须分开算：
        //   * 没缩放（输出等于区域）时是纯平移；
        //   * 缩放时（GPU 把 region 缩到 outWidth x outHeight）还要乘缩放比，
        //     否则光标会画在错误的缩放位置上——表现为"圈和光标不跟着画面一起缩"。
        const double scaleX = region.width > 0
            ? static_cast<double>(outWidth) / static_cast<double>(region.width)
            : 1.0;
        const double scaleY = region.height > 0
            ? static_cast<double>(outHeight) / static_cast<double>(region.height)
            : 1.0;
        const int x = static_cast<int>(static_cast<double>(cursor.ptScreenPos.x - region.x) * scaleX);
        const int y = static_cast<int>(static_cast<double>(cursor.ptScreenPos.y - region.y) * scaleY);
        // 图标本身也要跟着缩：直接 DrawIconEx 到缩小的画布上，尺寸不乘缩放比，
        // 光标在画面里就会显得比实际大一圈。
        const int drawnWidth = static_cast<int>(static_cast<double>(iconWidth) * scaleX);
        const int drawnHeight = static_cast<int>(static_cast<double>(iconHeight) * scaleY);

        // 阴影与抗锯齿边缘会溢出图标边界，留几像素余量。
        constexpr int g_margin = 4;
        const int marginX = static_cast<int>(static_cast<double>(g_margin) * scaleX);
        const int marginY = static_cast<int>(static_cast<double>(g_margin) * scaleY);
        const int left = x - marginX;
        const int top = y - marginY;
        const int right = x + drawnWidth + marginX;
        const int bottom = y + drawnHeight + marginY;

        // 与输出画面求交；完全不重叠就什么都不用画。
        const int clipLeft = left < 0 ? 0 : left;
        const int clipTop = top < 0 ? 0 : top;
        const int clipRight = right > outWidth ? outWidth : right;
        const int clipBottom = bottom > outHeight ? outHeight : bottom;
        if (clipLeft >= clipRight || clipTop >= clipBottom) {
            return empty;
        }
        const int clipWidth = clipRight - clipLeft;
        const int clipHeight = clipBottom - clipTop;

        // 一块只覆盖包围盒的 DIB，画完按行贴回 pixels。
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = clipWidth;
        info.bmiHeader.biHeight = -clipHeight;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        HDC screen = GetDC(nullptr);
        if (screen == nullptr) {
            return empty;
        }
        HDC memory = CreateCompatibleDC(screen);
        void* bits = nullptr;
        HBITMAP bitmap = memory != nullptr
            ? CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0)
            : nullptr;
        if (bitmap == nullptr || bits == nullptr) {
            if (memory != nullptr) {
                DeleteDC(memory);
            }
            ReleaseDC(nullptr, screen);
            return empty;
        }
        const HGDIOBJ previous = SelectObject(memory, bitmap);

        // DIB 自身的行跨度是 clipWidth*4，与帧缓冲的 rowBytes 不同，两个都要用对。
        const std::size_t clipBytes = static_cast<std::size_t>(clipWidth) * 4U;
        for (int row = 0; row < clipHeight; ++row) {
            std::memcpy(static_cast<std::uint8_t*>(bits) + static_cast<std::size_t>(row) * clipBytes,
                        pixels + static_cast<std::size_t>(clipTop + row) * rowBytes
                            + static_cast<std::size_t>(clipLeft) * 4U,
                        clipBytes);
        }
        // 光标在画布内的坐标：相对包围盒左上角，尺寸按缩放比给。
        DrawIconEx(memory, x - clipLeft, y - clipTop, cursor.hCursor, drawnWidth, drawnHeight, 0,
                   nullptr, DI_NORMAL);
        GdiFlush();
        // 贴回：整块包围盒，覆盖掉光标可能溢出的抗锯齿边缘。
        for (int row = 0; row < clipHeight; ++row) {
            std::memcpy(pixels + static_cast<std::size_t>(clipTop + row) * rowBytes
                            + static_cast<std::size_t>(clipLeft) * 4U,
                        static_cast<const std::uint8_t*>(bits)
                            + static_cast<std::size_t>(row) * clipBytes,
                        clipBytes);
        }

        SelectObject(memory, previous);
        DeleteObject(bitmap);
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        return RECT{clipLeft, clipTop, clipRight, clipBottom};
    }

    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    ComPtr<IDXGIOutputDuplication> m_duplication;
    /**
     * @brief prepare() 按区域中心点挑中的那块屏。
     * @note 必须留着而不是每次重建时重挑：重建走的 `CreateDXGIFactory1` 枚举结果可能
     *       和建设备时不同（热插拔、分辨率切换），重挑有可能会挑到另一块屏上，
     *       而那块的呈现内容与用户看到的不是一回事。
     */
    ComPtr<IDXGIOutput> m_pickedOutput;
    ComPtr<ID3D11Texture2D> m_regionTexture;
    ComPtr<ID3D11Texture2D> m_staging;
    HydrocapGrabRegion m_region{};
    /**
     * @brief 帧缓冲池。
     * @note 4K 一帧 23 MB，每帧新建都要让 CRT 重新向系统要页并逐页建映射：实测
     *       "分配"一项就吃掉 6.8 ms/帧，比整帧 memcpy（3.4 ms）还贵一倍。池化之后
     *       同一块内存反复使用，这笔开销只在头几帧出现。
     *       池里放的是 shared_ptr，引用计数就是"有没有人还在用"：use_count() == 1
     *       表示只有池自己持有，可以安全复用。
     */
    std::vector<std::shared_ptr<media::HydrocapFrameBuffer>> m_pool;
    /**
     * @brief 最近一张"已经画好叠加层"的帧，桌面没变化时直接原样再交一次。
     * @note 以前这里存的是 std::vector<std::uint8_t> 副本：每帧多拷一整屏（4K 下 2.2 ms，
     *       超时复用那条路还要再拷一次）。改成共享同一个帧缓冲后，复用是纯引用计数操作。
     *       这里只读使用，不改内容。
     */
    std::shared_ptr<media::HydrocapFrameBuffer> m_lastCompleted;
    /** @brief 当前 duplication 所属显示器在虚拟桌面里的左上角，见 createDuplication()。 */
    std::int32_t m_outputOriginX{0};
    std::int32_t m_outputOriginY{0};
    /**
     * @brief 是否已经拿到过一张**桌面呈现过**的帧。
     * @note 它决定 AcquireNextFrame 用不用长等待：首帧要等窗口，拿到之后超时即复用。
     *       "有没有内容"不看像素（全黑桌面也是有效画面），看 `LastPresentTime`。
     */
    bool m_hasFullFrame{false};
    /** @brief 复制接口已失效，下一次 grab 需要重建。 */
    bool m_needRecreate{false};
    /** @brief 下次允许重建的时刻（失败后 500 ms 节流）。 */
    std::chrono::steady_clock::time_point m_nextRecreateAttempt{};
    /** @brief 最近一次重建的失败原因；没有上一帧时用它报错。 */
    HydrocapStatus m_lastRecreateError{};
};

} // namespace

bool isDxgiDuplicationAvailable(const HydrocapGrabRegion& region) noexcept
{
    // 轻量探测：按区域所在屏反查适配器 → 在那块适配器上建设备 → 试 DuplicateOutput
    // → 试抓一帧。全程不读回像素，代价约 20~300 ms。
    //
    // **为什么必须先按区域反查适配器**：旧实现直接 `D3D11CreateDevice(nullptr,
    // HARDWARE, ...)` 建"默认适配器"的设备，再在该适配器上枚举 output。默认适配器
    // 未必是目标显示器所属的那块 GPU；跨适配器时 DuplicateOutput/AcquireNextFrame
    // 都可能成功，交出来的却是全零纹理，且 LastPresentTime 非零——探测、grab、
    // hasDesktopImage 三处都识别不出来。注意这是按 DXGI 规格修正（pDevice 必须属于
    // output 的适配器），本机四种后端实测画面均正常，没有复现到黑屏。
    if (!region.valid()) {
        return false;
    }
    const OutputPick pick =
        pickOutputForPoint(region.x + region.width / 2, region.y + region.height / 2);
    if (!pick.valid()) {
        // 区域不在任何显示器上：这本身就是配置错误，交由工厂报 DeviceUnavailable。
        return false;
    }
    ComPtr<IDXGIOutput1> output1;
    if (FAILED(pick.output.As(&output1)) || output1 == nullptr) {
        return false;
    }

    ComPtr<ID3D11Device> device;
    D3D_FEATURE_LEVEL obtained{};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    // 指定了适配器就只能配 D3D_DRIVER_TYPE_UNKNOWN（D3D11 的硬性规定，传 HARDWARE
    // 会 E_INVALIDARG）。这里**不退 WARP**：WARP 设备不支持桌面复制。
    if (FAILED(D3D11CreateDevice(pick.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                 nullptr, 0, D3D11_SDK_VERSION, &device, &obtained, nullptr))
        || device == nullptr) {
        return false;
    }

    ComPtr<IDXGIOutputDuplication> duplication;
    if (FAILED(output1->DuplicateOutput(device.Get(), &duplication)) || duplication == nullptr) {
        // 被别的程序占满（NOT_CURRENTLY_AVAILABLE）、锁屏（E_ACCESSDENIED）、
        // 或这块屏给不了复制接口（DXGI_ERROR_UNSUPPORTED）都走到这里。
        // 对 Auto 而言结论一样：这条链上现在用不了，交给下一个后端。
        return false;
    }

    // DuplicateOutput 成功**不等于**能抓到画面。实测某些会话（远程桌面、非交互桌面、
    // 部分虚拟机）会成功，但 AcquireNextFrame 永远超时。这里只验证"能不能拿到一帧"，
    // 不去 Map 检查像素：探测要尽量快（Auto 链上还排在 WGC 之后，能省则省），
    // 而且 Map 本身有明确代价——录制路径实测整屏读回一次 8.8~9.6 ms
    // （见 extractRegion 的说明），探测没必要为一次存在性检查付这笔钱。
    //
    // 也不用 `LastPresentTime` 当判据：静止桌面下它同样为 0，那样会把本来可用的 DDA
    // 误判成不可用。真正的"拿不到内容"由抓取侧 grab() 的首帧窗口处理。
    //
    // 注意探测能覆盖的范围：跨适配器拿到的全零帧在这里**查不出来**（能拿到帧、
    // LastPresentTime 也非零）。那一层由 pickOutputForPoint 从源头避免——探测和
    // 录制路径用的是同一套"按屏反查适配器"逻辑，所以不会出现"探测按默认适配器、
    // 录制按目标适配器"的口径分裂。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    bool gotFrame = false;
    while (std::chrono::steady_clock::now() < deadline) {
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> resource;
        if (FAILED(duplication->AcquireNextFrame(50, &info, &resource))) {
            continue;
        }
        (void)duplication->ReleaseFrame();
        gotFrame = true;
        break;
    }
    return gotFrame;
}

std::unique_ptr<HydrocapScreenGrabber> createDxgiScreenGrabber()
{
    return std::make_unique<HydrocapDxgiScreenGrabber>();
}

} // namespace hydrocap::capture
