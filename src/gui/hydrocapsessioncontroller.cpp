#include "gui/hydrocapsessioncontroller.h"

#include <windows.h>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointF>
#include <QSaveFile>
#include <QUuid>

#include "ipc/hydrocaplisessionfile.h"
#include "runtime/hydrocapruntime.h"

#include <QMetaObject>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <array>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace hydrocap::gui {
namespace {

/**
 * @brief 路径转 QString（走 UTF-8，避免非中文 Windows 上把中文路径变成 '?'）。
 * @param[in] path 路径。
 * @return 可展示的文本。
 */
QString fromPath(const std::filesystem::path& path)
{
    const std::u8string text = path.u8string();
    return QString::fromUtf8(reinterpret_cast<const char*>(text.data()), int(text.size()));
}

/**
 * @brief 失败状态转用户可见文案。
 * @param[in] status 失败原因。
 * @return 有 message 就用它，没有就退回错误码的稳定名字。
 */
QString statusText(const HydrocapStatus& status)
{
    if (!status.message().empty()) {
        return QString::fromUtf8(status.message().data(), int(status.message().size()));
    }
    return QString::fromUtf8(toString(status.code()).data(), int(toString(status.code()).size()));
}

/**
 * @brief 当前本地时间，ISO 8601 秒精度。
 * @return 形如 `2026-11-27T12:40:05`。
 * @note `session.json` 里这个字段只是给人看的；CLI 的 worker 写同样格式。
 */
std::string nowIso8601()
{
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char text[32]{};
    std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &local);
    return std::string{text};
}

/**
 * @brief 把虚拟键码转成可展示的按键名称。
 * @param[in] vkCode 虚拟键码。
 * @param[in] extended 是否为扩展键。
 * @return 按键名，取不到名称时返回带键码的兜底文本。
 */
QString keyName(const DWORD vkCode, const bool extended)
{
    const UINT scanCode = MapVirtualKeyW(vkCode, MAPVK_VK_TO_VSC);
    LONG keyData = LONG((scanCode & 0xFFu) << 16);
    if (extended) {
        keyData |= (1 << 24);
    }
    wchar_t buffer[64]{};
    const int length = GetKeyNameTextW(keyData, buffer, 64);
    QString name = length > 0 ? QString::fromWCharArray(buffer, length).trimmed() : QString();
    if (name.isEmpty()) {
        switch (vkCode) {
        case VK_SPACE: name = QStringLiteral("Space"); break;
        case VK_RETURN: name = QStringLiteral("Enter"); break;
        case VK_ESCAPE: name = QStringLiteral("Esc"); break;
        case VK_TAB: name = QStringLiteral("Tab"); break;
        case VK_BACK: name = QStringLiteral("Backspace"); break;
        case VK_DELETE: name = QStringLiteral("Delete"); break;
        case VK_INSERT: name = QStringLiteral("Insert"); break;
        case VK_HOME: name = QStringLiteral("Home"); break;
        case VK_END: name = QStringLiteral("End"); break;
        case VK_PRIOR: name = QStringLiteral("PageUp"); break;
        case VK_NEXT: name = QStringLiteral("PageDown"); break;
        case VK_LEFT: name = QStringLiteral("Left"); break;
        case VK_RIGHT: name = QStringLiteral("Right"); break;
        case VK_UP: name = QStringLiteral("Up"); break;
        case VK_DOWN: name = QStringLiteral("Down"); break;
        default: break;
        }
    }
    if (name.isEmpty()) {
        name = QStringLiteral("VK 0x%1").arg(vkCode, 2, 16, QLatin1Char('0')).toUpper();
    }
    return name;
}

} // namespace

/**
 * @brief 会话观察者的转发层。
 *
 * 这一层存在的唯一理由是线程：内核保证"回调在触发事件的线程上同步执行"，
 * 录制期间是采集线程。任何一处直接碰 QWidget 都是未定义行为，所以这里只做
 * `invokeMethod(..., QueuedConnection)`，把决策全部留给 UI 线程。
 *
 * 它还负责把"这条回调属于哪一次录制"随事件一起带过去：世代号在构造时固定，
 * 之后不再变——这正是 `start()` 失败后能丢弃陈旧事件（Preparing/Failed）的依据。
 */
class HydrocapSessionController::InputActivity final {
public:
    InputActivity(HydrocapSessionController& owner, const config::HydrocapVideoTrackConfig& video,
                  const QRectF& placement, unsigned shortcutKey, unsigned shortcutModifiers)
        : m_owner(owner), m_placement(placement), m_shortcutKey(shortcutKey),
          m_shortcutModifiers(shortcutModifiers)
    {
        if (video.regionEnabled) {
            m_screen = QRect(video.regionX, video.regionY, video.regionWidth, video.regionHeight);
        } else if (!video.windowId.empty()) {
            m_window = reinterpret_cast<HWND>(QString::fromStdString(video.windowId).toULongLong());
        } else if (video.deviceId.starts_with("monitor:")) {
            struct Selection { int remaining; QRect& screen; };
            Selection selection{QString::fromStdString(video.deviceId.substr(8)).toInt(), m_screen};
            EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT rect, LPARAM data) -> BOOL {
                auto& target = *reinterpret_cast<Selection*>(data);
                if (target.remaining-- != 0) {
                    return TRUE;
                }
                target.screen = QRect(rect->left, rect->top, rect->right - rect->left,
                                      rect->bottom - rect->top);
                return FALSE;
            }, reinterpret_cast<LPARAM>(&selection));
        } else {
            m_screen = QRect(0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
        }
    }

    ~InputActivity()
    {
        stop();
        if (!m_partPath.isEmpty()) {
            (void)QFile::remove(m_partPath);
        }
    }

    bool start()
    {
        InputActivity* expected = nullptr;
        if (!s_active.compare_exchange_strong(expected, this, std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
            return false;
        }
        // 钩子回调里逐条事件写临时文件（NDJSON），只有生成最终 .input.json 时才在
        // 保存线程里流式拼接成 JSON 对象。这样长录制不会把全部事件堆在内存里。
        m_partPath = QDir::tempPath() + QStringLiteral("/hydrocap-input-%1.part")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        m_parts.setFileName(m_partPath);
        if (!m_parts.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            m_parts.setFileName(QString());
            m_partPath.clear();
            if (s_active.load(std::memory_order_acquire) == this) {
                s_active.store(nullptr, std::memory_order_release);
            }
            return false;
        }
        {
            std::lock_guard lock(m_startMutex);
            m_ready = false;
            m_started = false;
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
        m_thread = std::thread([this] { hookThreadMain(); });
        {
            std::unique_lock lock(m_startMutex);
            m_readyCv.wait(lock, [this] { return m_ready; });
            if (!m_started) {
                lock.unlock();
                if (m_thread.joinable()) {
                    m_thread.join();
                }
                m_parts.close();
                (void)QFile::remove(m_partPath);
                m_partPath.clear();
                if (s_active.load(std::memory_order_acquire) == this) {
                    s_active.store(nullptr, std::memory_order_release);
                }
                return false;
            }
        }
        return true;
    }

    void stop()
    {
        if (s_active.load(std::memory_order_acquire) == this) {
            s_active.store(nullptr, std::memory_order_release);
        }
        std::thread thread;
        std::uint32_t threadId = 0;
        {
            std::lock_guard lock(m_startMutex);
            if (m_thread.joinable()) {
                thread = std::move(m_thread);
                threadId = m_threadId;
                m_threadId = 0;
                m_ready = false;
            }
        }
        if (thread.joinable()) {
            if (threadId != 0) {
                (void)::PostThreadMessageW(threadId, WM_QUIT, 0, 0);
            }
            thread.join();
        }
        {
            std::lock_guard lock(m_startMutex);
            m_keyboard = nullptr;
            m_mouse = nullptr;
        }
        // stop() 之后钩子线程已退出，这里独占缓冲区并收尾临时文件。
        flush();
        if (m_parts.isOpen()) {
            m_parts.close();
        }
    }

    bool save(const QString& path) const
    {
        if (m_writeFailed || m_partPath.isEmpty()) {
            return false;
        }
        QFile parts(m_partPath);
        if (!parts.open(QIODevice::ReadOnly)) {
            return false;
        }
        QSaveFile file(path + QStringLiteral(".input.json"));
        if (!file.open(QIODevice::WriteOnly)) {
            return false;
        }
        const QByteArray head = "{\"version\":1,\"events\":[";
        if (file.write(head) != head.size()) {
            return false;
        }
        bool first = true;
        QByteArray line;
        while (!(line = parts.readLine()).isEmpty()) {
            while (line.endsWith('\n') || line.endsWith('\r')) {
                line.chop(1);
            }
            if (line.isEmpty()) {
                continue;
            }
            if (!first && file.write(",", 1) != 1) {
                return false;
            }
            first = false;
            if (file.write(line) != line.size()) {
                return false;
            }
        }
        const QByteArray tail = "]}";
        if (file.write(tail) != tail.size() || !file.commit()) {
            return false;
        }
        (void)QFile::remove(m_partPath);
        return true;
    }

    /** @brief 开录时先记下光标当前位置，让从第一帧开始的跟随效果也有可用轨迹。 */
    void seedCursor()
    {
        POINT point{};
        if (GetCursorPos(&point)) {
            move(point);
        }
    }

private:
    bool collecting() const
    {
        return !m_shielded && m_owner.recordingInputActive();
    }

    void flush()
    {
        if (m_buffer.isEmpty() || !m_parts.isOpen()) {
            return;
        }
        if (m_parts.write(m_buffer) != m_buffer.size()) {
            m_writeFailed = true;
        }
        m_buffer.clear();
    }

    void append(QJsonObject event, qint64 ms)
    {
        if (m_writeFailed) {
            return;
        }
        event.insert(QStringLiteral("ms"), ms);
        m_buffer += QJsonDocument(event).toJson(QJsonDocument::Compact);
        m_buffer += '\n';
        if (m_buffer.size() >= 64 * 1024) {
            flush();
        }
    }

    bool mapPoint(POINT point, QPointF& mapped) const
    {
        QRect rect = m_screen;
        if (m_window) {
            RECT client{};
            POINT origin{};
            if (!GetClientRect(m_window, &client) || !ClientToScreen(m_window, &origin)) {
                return false;
            }
            rect = QRect(origin.x, origin.y, client.right, client.bottom);
        }
        if (m_placement.isEmpty() || rect.width() <= 0 || rect.height() <= 0
            || !rect.contains(point.x, point.y)) {
            return false;
        }
        mapped.setX(m_placement.x() + m_placement.width() * (point.x - rect.x()) / rect.width());
        mapped.setY(m_placement.y() + m_placement.height() * (point.y - rect.y()) / rect.height());
        return true;
    }

    void click(POINT point)
    {
        QPointF mapped;
        if (!mapPoint(point, mapped)) {
            return;
        }
        append({{QStringLiteral("kind"), QStringLiteral("click")},
                {QStringLiteral("x"), mapped.x()}, {QStringLiteral("y"), mapped.y()}},
               m_owner.recordingElapsedMs());
    }

    void move(POINT point)
    {
        const qint64 now = m_owner.recordingElapsedMs();
        if (m_lastMoveTime >= 0 && now - m_lastMoveTime < 33) {
            return;
        }
        QPointF mapped;
        if (!mapPoint(point, mapped)) {
            return;
        }
        if (m_lastMoveTime >= 0
            && std::abs(mapped.x() - m_lastMovePoint.x()) + std::abs(mapped.y() - m_lastMovePoint.y())
                < 0.0005) {
            return;
        }
        append({{QStringLiteral("kind"), QStringLiteral("move")},
                {QStringLiteral("x"), mapped.x()}, {QStringLiteral("y"), mapped.y()}},
               now);
        m_lastMoveTime = now;
        m_lastMovePoint = mapped;
    }

    QString cachedKeyName(const DWORD vkCode, const bool extended)
    {
        const int index = int(vkCode & 0xFFu) + (extended ? 256 : 0);
        QString& name = m_keyNames[index];
        if (name.isEmpty()) {
            name = keyName(vkCode, extended);
        }
        return name;
    }

    static LRESULT CALLBACK mouseEvent(int code, WPARAM message, LPARAM data)
    {
        auto* activity = s_active.load(std::memory_order_acquire);
        if (code == HC_ACTION && activity) {
            const auto& event = *reinterpret_cast<const MSLLHOOKSTRUCT*>(data);
            if (!(event.flags & LLMHF_INJECTED) && activity->collecting()) {
                if (message == WM_MOUSEMOVE) {
                    activity->move(event.pt);
                } else if (message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN
                           || message == WM_MBUTTONDOWN || message == WM_XBUTTONDOWN) {
                    activity->click(event.pt);
                }
            }
        }
        return CallNextHookEx(nullptr, code, message, data);
    }

    static LRESULT CALLBACK keyboardEvent(int code, WPARAM message, LPARAM data)
    {
        auto* activity = s_active.load(std::memory_order_acquire);
        if (code == HC_ACTION && activity) {
            const auto& event = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
            if (!(event.flags & LLKHF_INJECTED)) {
                const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
                if (activity->m_shortcutKey && event.vkCode == activity->m_shortcutKey) {
                    unsigned modifiers = 0;
                    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) modifiers |= MOD_CONTROL;
                    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) modifiers |= MOD_SHIFT;
                    if (GetAsyncKeyState(VK_MENU) & 0x8000) modifiers |= MOD_ALT;
                    if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) modifiers |= MOD_WIN;
                    const bool shortcut = modifiers == activity->m_shortcutModifiers;
                    if (down && shortcut && !activity->m_shortcutHeld) {
                        activity->m_shielded = !activity->m_shielded;
                        activity->m_shortcutHeld = true;
                        MessageBeep(activity->m_shielded ? MB_ICONWARNING : MB_OK);
                    }
                    if (activity->m_shortcutHeld) {
                        activity->m_shortcutHeld = down;
                        return 1;
                    }
                }
                if (down && activity->collecting()
                    && event.vkCode != VK_LCONTROL && event.vkCode != VK_RCONTROL
                    && event.vkCode != VK_LSHIFT && event.vkCode != VK_RSHIFT
                    && event.vkCode != VK_LMENU && event.vkCode != VK_RMENU
                    && event.vkCode != VK_LWIN && event.vkCode != VK_RWIN) {
                    const bool extended = (event.flags & LLKHF_EXTENDED) != 0;
                    activity->append({{QStringLiteral("kind"), QStringLiteral("key")},
                                      {QStringLiteral("key"),
                                       activity->cachedKeyName(event.vkCode, extended)},
                                      {QStringLiteral("vk"), int(event.vkCode)}},
                                     activity->m_owner.recordingElapsedMs());
                }
            }
        }
        return CallNextHookEx(nullptr, code, message, data);
    }

    void hookThreadMain()
    {
        MSG message{};
        (void)::PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        const DWORD threadId = ::GetCurrentThreadId();
        HHOOK keyboard =
            ::SetWindowsHookExW(WH_KEYBOARD_LL, keyboardEvent, ::GetModuleHandleW(nullptr), 0);
        HHOOK mouse = keyboard != nullptr
            ? ::SetWindowsHookExW(WH_MOUSE_LL, mouseEvent, ::GetModuleHandleW(nullptr), 0)
            : nullptr;
        {
            std::lock_guard lock(m_startMutex);
            m_threadId = static_cast<std::uint32_t>(threadId);
            m_keyboard = keyboard;
            m_mouse = mouse;
            m_started = keyboard != nullptr && mouse != nullptr;
            if (!m_started) {
                if (mouse != nullptr) {
                    (void)::UnhookWindowsHookEx(mouse);
                }
                if (keyboard != nullptr) {
                    (void)::UnhookWindowsHookEx(keyboard);
                }
                m_keyboard = nullptr;
                m_mouse = nullptr;
            }
            m_ready = true;
        }
        m_readyCv.notify_all();
        if (!m_started) {
            return;
        }
        while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
            (void)::TranslateMessage(&message);
            (void)::DispatchMessageW(&message);
        }
        if (mouse != nullptr) {
            (void)::UnhookWindowsHookEx(mouse);
        }
        if (keyboard != nullptr) {
            (void)::UnhookWindowsHookEx(keyboard);
        }
    }

    inline static std::atomic<InputActivity*> s_active{nullptr};
    HydrocapSessionController& m_owner;
    QRectF m_placement;
    const unsigned m_shortcutKey;
    const unsigned m_shortcutModifiers;
    QRect m_screen;
    HWND m_window{nullptr};
    HHOOK m_keyboard{nullptr};
    HHOOK m_mouse{nullptr};
    std::mutex m_startMutex;
    std::condition_variable m_readyCv;
    std::thread m_thread;
    std::uint32_t m_threadId{0};
    bool m_ready{false};
    bool m_started{false};
    QFile m_parts;
    QString m_partPath;
    QByteArray m_buffer;
    bool m_writeFailed{false};
    std::array<QString, 512> m_keyNames;
    bool m_shielded{false};
    bool m_shortcutHeld{false};
    qint64 m_lastMoveTime{-1};
    QPointF m_lastMovePoint;
};

bool HydrocapSessionController::startInputActivity(const config::HydrocapVideoTrackConfig& video,
                                                const QRectF& screenPlacement, unsigned shortcutKey,
                                                unsigned shortcutModifiers)
{
    if (m_inputActivity) {
        m_inputActivity->stop();
        m_inputActivity.reset();
    }
    auto activity = std::make_unique<InputActivity>(*this, video, screenPlacement,
                                                   shortcutKey, shortcutModifiers);
    if (!activity->start()) {
        m_inputCapture.store(false, std::memory_order_release);
        return false;
    }
    m_inputActivity = std::move(activity);
    return true;
}

void HydrocapSessionController::stopInputActivity()
{
    if (m_inputActivity) {
        m_inputActivity->stop();
        m_inputActivity.reset();
    }
    m_inputCapture.store(false, std::memory_order_release);
}

class HydrocapSessionController::Observer final : public port::IHydrocapSessionObserver {
public:
    /**
     * @brief 构造。
     * @param[in] owner      转发目标；生命周期由控制器自己保证（观察者是它的成员）。
     * @param[in] generation 本次录制的世代号。
     */
    Observer(HydrocapSessionController& owner, std::uint64_t generation) noexcept
        : m_owner(owner)
        , m_generation(generation)
    {
    }

    void onStateChanged(port::HydrocapSessionState state) override
    {
        auto* owner = &m_owner;
        const std::uint64_t generation = m_generation;
        QMetaObject::invokeMethod(
            owner, [owner, state, generation] { owner->handleState(state, generation); },
            Qt::QueuedConnection);
    }

    void onError(const HydrocapStatus& status) override
    {
        // 错误文案只在这里出现一次：随后状态转 Failed，那条分支只有状态没有原因。
        const QString message = statusText(status);
        auto* owner = &m_owner;
        const std::uint64_t generation = m_generation;
        QMetaObject::invokeMethod(
            owner, [owner, message, generation] { owner->handleSessionError(message, generation); },
            Qt::QueuedConnection);
    }

    void onWarning(const HydrocapStatus& warning) override
    {
        const QString message = statusText(warning);
        auto* owner = &m_owner;
        const std::uint64_t generation = m_generation;
        QMetaObject::invokeMethod(
            owner,
            [owner, message, generation] { owner->handleSessionWarning(message, generation); },
            Qt::QueuedConnection);
    }

    // 产物路径由 stop() 的返回值给出，比回调更准（它带着最终文件名）；这里不重复。
    void onCompleted(const port::HydrocapSessionResult& /*result*/) override {}

private:
    HydrocapSessionController& m_owner; /**< 转发目标。 */
    std::uint64_t m_generation;       /**< 本次录制的世代号，构造后不变。 */
};

HydrocapSessionController::HydrocapSessionController(runtime::HydrocapRuntime& runtime, QObject* parent)
    : QObject(parent)
    , m_runtime(runtime)
{
    m_pollTimer.setInterval(200);
    m_pollTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_pollTimer, &QTimer::timeout, this, &HydrocapSessionController::poll);
}

HydrocapSessionController::~HydrocapSessionController()
{
    shutdown();
}

bool HydrocapSessionController::isBusy() const
{
    if (!m_session) {
        return false;
    }
    switch (m_session->state()) {
    case port::HydrocapSessionState::Preparing:
    case port::HydrocapSessionState::Recording:
    case port::HydrocapSessionState::Paused:
    case port::HydrocapSessionState::Finalizing:
        return true;
    default:
        return false;
    }
}

QString HydrocapSessionController::prepare(const config::HydrocapRecordingConfig& config)
{
    if (m_session != nullptr || m_stopThread.joinable()) {
        return tr("上一次录制仍在保存，请稍候");
    }

    switch (m_sessionLock.acquire()) {
    case ipc::HydrocapSessionLock::Outcome::Acquired:
        break;
    case ipc::HydrocapSessionLock::Outcome::Busy:
        return tr("已有录制正在进行（本程序或 hydrocap_cli），请等待其结束后重试");
    case ipc::HydrocapSessionLock::Outcome::Failed:
        return tr("无法建立录制锁（错误码 %1），录制未开始")
            .arg(static_cast<int>(m_sessionLock.lastError()));
    }

    auto created = m_runtime.sessions->create(config);
    if (!created.ok()) {
        m_sessionLock.release();
        return statusText(created.status());
    }
    auto session = std::move(created).value();

    // 观察者等 prepare() 成功后再挂：prepare 内部的 Preparing 状态变化不需要
    // 在倒计时开始前抢着刷界面，失败也由返回值直接报给调用方。
    const HydrocapStatus preparedSession = session->prepare();
    if (!preparedSession.ok()) {
        std::filesystem::path partial = session->outputPath();
        partial += ".part";
        session.reset();
        std::error_code error;
        std::filesystem::remove(partial, error);
        m_sessionLock.release();
        return statusText(preparedSession);
    }

    ++m_generation;
    m_observer = std::make_unique<Observer>(*this, m_generation);
    session->attach(m_observer.get());
    m_session = std::move(session);
    m_prepared = true;
    m_outputPath = m_session->outputPath();
    m_pendingError.clear();
    return {};
}

void HydrocapSessionController::discardPrepared()
{
    if (!m_prepared || m_session == nullptr || m_stopThread.joinable()) {
        return;
    }

    std::filesystem::path partial = m_session->outputPath();
    partial += ".part";

    // 作废这一次准备的排队事件，再销毁会话：析构会关设备、关编码器、放弃封装器。
    ++m_generation;
    m_session->attach(nullptr);
    releaseSession();

    // prepare() 已经建过 `<目标>.part`（只有文件头，没有任何帧），取消时删掉，
    // 不让用户在一个什么都没录的目录里看到一个空壳。
    std::error_code error;
    std::filesystem::remove(partial, error);
}

QString HydrocapSessionController::start(const config::HydrocapRecordingConfig& config)
{
    if (m_stopThread.joinable()) {
        return tr("上一次录制仍在保存，请稍候");
    }

    // 倒计时期间已经 prepare 过：这里只需要起采集源，不再重复打开设备/编码器。
    if (m_prepared && m_session != nullptr) {
        const HydrocapStatus started = m_session->start();
        if (!started.ok()) {
            // 与 discardPrepared() 同一口径：prepare 已经建出只有文件头的 .part，
            // 起采集失败后这个空壳也要删掉，否则用户会看到“失败但多了个文件”。
            std::filesystem::path partial = m_session->outputPath();
            partial += ".part";
            // 与普通 start 失败同一口径：作废排队回调，界面由调用方复位。
            m_session->attach(nullptr);
            ++m_generation;
            releaseSession();
            std::error_code error;
            std::filesystem::remove(partial, error);
            return statusText(started);
        }

        m_prepared = false;
        m_pendingError.clear();
        m_lastDurationMs = 0;
        m_lastFramesWritten = 0;
        m_lastDroppedFrames = 0;
        m_outputPath = m_session->outputPath();
        m_startedAt = nowIso8601();
        {
            std::lock_guard lock(m_timeMutex);
            m_wallClock.start();
            m_pausedMs = 0;
            m_pauseBeganMs = -1;
        }
        m_inputCapture.store(true, std::memory_order_release);
        if (m_inputActivity) {
            m_inputActivity->seedCursor();
        }
        publishRecord(m_session->state());
        m_pollTimer.start();
        return {};
    }

    if (m_session != nullptr) {
        return tr("上一次录制仍在保存，请稍候");
    }

    // 先拿锁再建设备：锁被占说明别处正在录（CLI 的 --record / --start 的 worker），
    // 这时候连会话都不该造——造了也会在开设备时失败，报错还不如说清"谁在占着"。
    switch (m_sessionLock.acquire()) {
    case ipc::HydrocapSessionLock::Outcome::Acquired:
        break;
    case ipc::HydrocapSessionLock::Outcome::Busy:
        return tr("已有录制正在进行（本程序或 hydrocap_cli），请等待其结束后重试");
    case ipc::HydrocapSessionLock::Outcome::Failed:
        return tr("无法建立录制锁（错误码 %1），录制未开始")
            .arg(static_cast<int>(m_sessionLock.lastError()));
    }

    auto created = m_runtime.sessions->create(config);
    if (!created.ok()) {
        m_sessionLock.release();
        return statusText(created.status());
    }
    auto session = std::move(created).value();

    // 新一代开始：上一代（上一次录制）残留的排队事件到这里为止。
    ++m_generation;
    m_observer = std::make_unique<Observer>(*this, m_generation);

    // 观察者要在 start() 之前挂上：Preparing → Recording 这两跳就发生在 start() 里面。
    session->attach(m_observer.get());

    const HydrocapStatus started = session->start();
    if (!started.ok()) {
        // start() 已经同步发过 Preparing，失败路径上还排了 onError + Failed；
        // 它们此刻都在 UI 队列里，attach(nullptr) 撤不掉。它们是"这次没开始"的余波，
        // 不是要报给用户的事件——界面由调用方复位，原因由返回值给出。
        // 世代号加一，让这些已经排上队的事件统统落空。
        session->attach(nullptr);
        ++m_generation;
        m_observer.reset();
        m_sessionLock.release();
        return statusText(started);
    }

    m_session = std::move(session);
    m_pendingError.clear();
    m_lastDurationMs = 0;
    m_lastFramesWritten = 0;
    m_lastDroppedFrames = 0;
    m_outputPath = m_session->outputPath();
    m_startedAt = nowIso8601();
    {
        std::lock_guard lock(m_timeMutex);
        m_wallClock.start();
        m_pausedMs = 0;
        m_pauseBeganMs = -1;
    }
    m_inputCapture.store(true, std::memory_order_release);
    if (m_inputActivity) {
        m_inputActivity->seedCursor();
    }

    // 先落一次 session.json：`--status` 在开始后的第一秒内就能看到 recording。
    publishRecord(m_session->state());
    m_pollTimer.start();

    // 不在这里补发一次 stateChanged(Recording)：那一次是同线程直连、立即执行，
    // 会抢在队列里的 Preparing / Recording 之前，用户看到的是"正在录制 → 正在准备…
    // → 正在录制"。首次状态只交给回调，顺序由内核决定。
    return {};
}

void HydrocapSessionController::stop()
{
    if (!m_session || m_stopThread.joinable()) {
        return;
    }

    m_inputCapture.store(false, std::memory_order_release);
    m_pollTimer.stop();
    if (m_inputActivity) {
        m_inputActivity->stop();
    }

    // 不变量：保存线程存活期间绝不 reset m_session。
    //   * handleFinished 先 join 再 reset；
    //   * handleState 的失败分支见到 joinable() 直接返回；
    //   * shutdown 先 join 再 reset。
    // 所以捕获裸指针是安全的，而且比在 lambda 里反复读成员更明确——后者正是原先
    // "后台线程读 m_session、UI 线程 reset"的那个 data race。
    port::IHydrocapRecordingSession* session = m_session.get();
    m_stopThread = std::thread([this, session] {
        // 同步保存：停采集 → flush → close/finalize → 换封装发布成品。
        // 这段时间界面必须还能响应，所以整段放在这里，结果用队列投回 UI 线程。
        auto stopped = session->stop();
        if (stopped.ok()) {
            const QString path = fromPath(stopped.value().outputPath);
            const bool inputSaved = !m_inputActivity || m_inputActivity->save(path);
            if (!inputSaved) {
                QMetaObject::invokeMethod(this, &HydrocapSessionController::inputActivitySaveFailed,
                                          Qt::QueuedConnection);
            }
            QMetaObject::invokeMethod(
                this, [this, path] { handleFinished(path, QString()); }, Qt::QueuedConnection);
            return;
        }
        const QString error = statusText(stopped.status());
        QMetaObject::invokeMethod(
            this, [this, error] { handleFinished(QString(), error); }, Qt::QueuedConnection);
    });
}

QString HydrocapSessionController::pause()
{
    // 保存线程正在同一个对象上跑 stop()：这条请求只能排队，直接在 UI 线程上撞过去
    // 会与 join 里的采集线程停等交错，结果不确定。
    if (!m_session || m_stopThread.joinable()) {
        return tr("当前无可暂停的录制");
    }

    const HydrocapStatus paused = m_session->pause();
    if (!paused.ok()) {
        return statusText(paused);
    }
    {
        std::lock_guard lock(m_timeMutex);
        if (m_pauseBeganMs < 0) {
            m_pauseBeganMs = m_wallClock.isValid() ? m_wallClock.elapsed() : 0;
        }
    }
    return {};
}

QString HydrocapSessionController::resume()
{
    if (!m_session || m_stopThread.joinable()) {
        return tr("当前无可继续的录制");
    }

    const HydrocapStatus resumed = m_session->resume();
    if (!resumed.ok()) {
        return statusText(resumed);
    }
    {
        std::lock_guard lock(m_timeMutex);
        if (m_pauseBeganMs >= 0 && m_wallClock.isValid()) {
            m_pausedMs += m_wallClock.elapsed() - m_pauseBeganMs;
            m_pauseBeganMs = -1;
        }
    }
    return {};
}

void HydrocapSessionController::shutdown()
{
    m_inputCapture.store(false, std::memory_order_release);
    m_pollTimer.stop();

    if (m_stopThread.joinable()) {
        m_stopThread.join();
    }

    // 关窗之后队列里剩下的回调只会去碰一个正在拆的界面；作废它们。
    ++m_generation;

    if (m_prepared) {
        // 倒计时还没结束，会话只准备了设备/编码器，没有开始录；不要走 stop()，
        // 它只接受 Recording/Paused，会绕过准备阶段的清理。
        discardPrepared();
        return;
    }

    if (m_session) {
        // 关窗时的最后一次保存。已处于 Completed 时它只会做清理并返回状态错误，不影响文件。
        if (m_inputActivity) {
            m_inputActivity->stop();
        }
        const auto stopped = m_session->stop();
        if (stopped.ok() && m_inputActivity) {
            if (!m_inputActivity->save(fromPath(stopped.value().outputPath))) {
                emit inputActivitySaveFailed();
            }
        }
        releaseSession();
        return;
    }
    stopInputActivity();
    m_sessionLock.release();
}

void HydrocapSessionController::releaseSession()
{
    stopInputActivity();
    m_session.reset();
    m_observer.reset();
    m_prepared = false;
    m_sessionLock.release();

    // 只删自己写的那一条。GUI 空闲时 CLI 的前台录制也会写同一个 session.json，
    // 那时本控制器没有会话、走不到这里；这面旗子是把"谁写的谁删"写死，防止以后
    // 有人把 releaseSession() 挪到别的路径上，顺手删掉别人正在用的记录。
    if (m_recordWritten) {
        ipc::removeSessionRecord(ipc::sessionFilePath());
        m_recordWritten = false;
    }
}

void HydrocapSessionController::handleState(port::HydrocapSessionState state,
                                          std::uint64_t generation)
{
    if (generation != m_generation) {
        // 已经被作废的那次录制留下的排队事件（典型场景：start() 失败后的 Preparing /
        // Failed）。照旧处理就会把界面倒回"正在准备…"，再弹第二个错误框。
        return;
    }

    emit stateChanged(state);

    // 记录里的状态也要跟上来。`stop()` 一进来就停了 poll 定时器，此后的状态变化
    // 只能靠这里写：不补这一笔，`session.json` 会一直停在最后一次 poll 写的
    // "recording"。
    // 写的是**回调带来的 state**，不是 `m_session->state()`：保存很快时内核发完
    // Finalizing 立刻就 Completed，等 UI 处理这条事件时会话已经是 Completed，读成员
    // 会把记录写成 completed——界面在"正在保存"，记录却说已经完了。
    // 只写"还占着设备"的几跳：Failed / Completed 之后记录马上会被删掉。
    switch (state) {
    case port::HydrocapSessionState::Preparing:
    case port::HydrocapSessionState::Recording:
    case port::HydrocapSessionState::Paused:
    case port::HydrocapSessionState::Finalizing: publishRecord(state); break;
    default: break;
    }

    if (state != port::HydrocapSessionState::Failed) {
        return;
    }

    m_inputCapture.store(false, std::memory_order_release);
    m_pollTimer.stop();

    // 停止线程正在保存时，由它投回来的 handleFinished 报错；这里重复报就成了两个弹窗。
    if (m_stopThread.joinable()) {
        return;
    }

    QString message = m_pendingError;
    m_pendingError.clear();

    if (!m_session) {
        // 契约上走不到：Failed 只在本次录制的会话还在时发出。留着是为了不改"失败一定
        // 报一次"的口径。
        emit failed(message.isEmpty() ? tr("录制过程中发生错误，会话已终止") : message);
        return;
    }

    // Failed 是终态，`stop()` 只做清理并交回首个错误，不会复活会话——但"清理"不等于
    // "很快"：内核走 alreadyFailed 分支的 teardown()，要 join 两条采集线程、关两个编码器、
    // abort 封装器。这是同步等待，与正常停止同一类，同样不能压在 UI 线程上。
    // 所以这里只起线程，结果由 handleFailure 投回 UI 线程再报。
    port::IHydrocapRecordingSession* session = m_session.get();
    m_stopThread = std::thread([this, session, message] {
        const auto stopped = session->stop();
        QString reason = message;
        if (reason.isEmpty()) {
            // onError 没送到时，stop() 的返回值是唯一的原因来源。
            reason = stopped.ok() ? QString() : statusText(stopped.status());
        }
        QMetaObject::invokeMethod(
            this, [this, reason] { handleFailure(reason); }, Qt::QueuedConnection);
    });
}

void HydrocapSessionController::handleFailure(const QString& message)
{
    if (m_stopThread.joinable()) {
        m_stopThread.join();
    }
    if (!m_session) {
        // 已经被处理过（正常停止的 handleFinished 抢先收过尾并报过错）。
        return;
    }

    releaseSession();
    emit failed(message.isEmpty() ? tr("录制过程中出错，会话已终止") : message);
}

void HydrocapSessionController::handleSessionError(const QString& message, std::uint64_t generation)
{
    if (generation != m_generation) {
        return;
    }
    m_pendingError = message;
}

void HydrocapSessionController::handleSessionWarning(const QString& message,
                                                     std::uint64_t generation)
{
    if (generation != m_generation || message.isEmpty()) {
        return;
    }
    emit warningOccurred(message);
}

void HydrocapSessionController::handleFinished(const QString& outputPath, const QString& error)
{
    if (m_stopThread.joinable()) {
        m_stopThread.join();
    }
    if (!m_session) {
        // Failed 分支已经收过尾并报过错。
        return;
    }

    releaseSession();

    if (!error.isEmpty()) {
        emit failed(error);
        return;
    }
    emit finished(outputPath);
}

void HydrocapSessionController::poll()
{
    if (!m_session) {
        return;
    }
    // 保存线程正在同一个对象上跑 stop()。stats() 的契约只承诺"任意时刻可调"，
    // 没有承诺与另一线程的 stop() 并发安全；这一格窗口很窄，但没有理由留着。
    if (m_stopThread.joinable()) {
        return;
    }

    const port::HydrocapSessionStats stats = m_session->stats();
    // `stats.elapsed` 是"已经编码到哪儿"：4K 标注合成把编码线程拖慢时它会停住，
    // 用户就会看到录制计时卡死。墙钟按真实时间走（扣掉暂停），两者取大保证单调；
    // 计数器只负责显示，成片时长仍由内核按实际写入的包算。
    const qint64 wallMs = recordingElapsedMs();
    const qint64 encodedMs = static_cast<qint64>(stats.elapsed.count() / 1'000'000);
    const qint64 elapsedMs = encodedMs > wallMs ? encodedMs : wallMs;
    m_lastDurationMs = elapsedMs;
    m_lastFramesWritten = stats.frameCount;
    m_lastDroppedFrames = stats.droppedFrames;
    emit elapsedChanged(elapsedMs);
    emit metricsChanged(stats.frameCount, stats.droppedFrames, stats.fps, stats.bytesWritten);

    // 与 CLI 的 worker 同频（200 ms）刷新同一条记录：GUI 录制期间 `--status` 读到的
    // 就是这里写的内容。GUI 没有控制管道，所以必须显式标 foreground。
    // 这里读一次当前状态是恰当的：定时轮询没有任何"回调带的状态"可言。
    publishRecord(m_session->state());
}

qint64 HydrocapSessionController::recordingElapsedMs() const
{
    std::lock_guard lock(m_timeMutex);
    if (!m_wallClock.isValid()) {
        return 0;
    }
    const qint64 nowMs = m_wallClock.elapsed();
    return nowMs - (m_pausedMs + (m_pauseBeganMs >= 0 ? nowMs - m_pauseBeganMs : 0));
}

bool HydrocapSessionController::recordingInputActive() const
{
    if (!m_inputCapture.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard lock(m_timeMutex);
    return m_wallClock.isValid() && m_pauseBeganMs < 0;
}

void HydrocapSessionController::publishRecord(port::HydrocapSessionState state)
{
    if (!m_session) {
        return;
    }

    if (!m_stopThread.joinable()) {
        const port::HydrocapSessionStats stats = m_session->stats();
        const qint64 wallMs = recordingElapsedMs();
        const qint64 encodedMs = static_cast<qint64>(stats.elapsed.count() / 1'000'000);
        m_lastDurationMs = encodedMs > wallMs ? encodedMs : wallMs;
        m_lastFramesWritten = stats.frameCount;
        m_lastDroppedFrames = stats.droppedFrames;
    }

    ipc::HydrocapSessionRecord record;
    record.pid = ipc::currentProcessId();
    record.output = m_outputPath;
    record.startedAt = m_startedAt;
    record.state = std::string(port::toString(state));
    record.foreground = true;
    record.durationMs = m_lastDurationMs;
    record.framesWritten = m_lastFramesWritten;
    record.droppedFrames = m_lastDroppedFrames;
    record.paused = state == port::HydrocapSessionState::Paused;

    // 写不进去只是降级（`--status` 读不到实时状态），不该打断录制。
    // 但"写成功过"要记下来：保存时只删自己确实写出去的那条记录。
    if (ipc::writeSessionRecord(ipc::sessionFilePath(), record).ok()) {
        m_recordWritten = true;
    }
}

} // namespace hydrocap::gui
