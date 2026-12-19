// AC-22：**真**强杀之后，`.part` 里已写的内容必须仍然可播。
//
// 为什么不用代理（"不调 finalize 就放手"）：那样验不到最关键的一件事——操作系统的
// 写缓冲有没有真的落盘。而"强杀后还能不能播"的全部内容就是这件事。
//
// 做法：启动一个真实进程（tools/record_probe，只负责开始录然后等着被杀），
// TerminateProcess，然后把这个进程没机会收尾的文件读回来。
//
// 它在有桌面会话的机器上必须实际通过；没有桌面（GDI 抓屏直接失败）时工具会立刻退出，
// 那种情况跳过并说明原因——跳过不等于测过。

#include <gtest/gtest.h>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace hydrocap {
namespace {

namespace fs = std::filesystem;

/**
 * @brief 每个用例一个独立临时目录。
 */
class HydrocapTempDir final {
public:
    HydrocapTempDir()
    {
        static int counter = 0;
        ++counter;
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        m_path = fs::temp_directory_path()
               / ("hydrocap_recover_" + std::to_string(static_cast<long long>(ticks)) + "_"
                  + std::to_string(counter));
        std::error_code error;
        fs::remove_all(m_path, error);
        fs::create_directories(m_path);
    }

    ~HydrocapTempDir()
    {
        std::error_code error;
        fs::remove_all(m_path, error);
    }

    HydrocapTempDir(const HydrocapTempDir&) = delete;
    HydrocapTempDir& operator=(const HydrocapTempDir&) = delete;

    [[nodiscard]] const fs::path& path() const noexcept { return m_path; }

private:
    fs::path m_path;
};

/**
 * @brief 把 UTF-8 转成宽字符。
 * @param[in] utf8 源字符串。
 * @return 宽字符版本。
 * @note 进程路径可能含中文（用户名、目录名），CreateProcessA 会按系统 ANSI 代码页解码，
 *       那些字符就废了。统一走 W 版本 + 显式转 UTF-8。
 */
std::wstring widen(const char* utf8)
{
    const int size = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (size <= 1) {
        return std::wstring{};
    }
    std::wstring buffer(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, buffer.data(), size);
    buffer.pop_back(); // 去掉 MultiByteToWideChar 写进去的结尾 0
    return buffer;
}

/**
 * @brief 路径转 UTF-8。
 * @param[in] path 文件路径。
 * @return UTF-8 字符串。
 */
std::string toUtf8(const fs::path& path)
{
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

/**
 * @brief 目录里第一个 `.part` 文件。
 * @param[in] directory 目录。
 * @return 路径；没有时为空。
 */
fs::path findPartFile(const fs::path& directory)
{
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(directory, error)) {
        if (entry.path().extension() == ".part") {
            return entry.path();
        }
    }
    return {};
}

/**
 * @brief 只读地数一下此刻能从文件里读出多少个包。
 * @param[in] path 待读文件（可能是正在被另一个进程追加的文件）。
 * @return 包数；打不开或读不出流信息返回 -1。
 * @note 用"能读出包"而不是"文件非空"来判定可杀时机：`writeHeader()` 在采集源启动之前
 *       就完成了（`session.cpp` 里 openPipeline 的顺序），那一刻文件已经非空，但里面
 *       一个包都没有。按大小判定会在这个窗口里杀掉进程，得到一个"能打开、没有包"的
 *       文件——`EXPECT_GT(packets, 0)` 于是随机变红，而那与"强杀后还能不能播"无关。
 */
int countReadablePackets(const fs::path& path)
{
    AVFormatContext* context = nullptr;
    const std::string utf8 = toUtf8(path);
    if (avformat_open_input(&context, utf8.c_str(), nullptr, nullptr) < 0) {
        avformat_close_input(&context);
        return -1;
    }

    int packets = 0;
    if (avformat_find_stream_info(context, nullptr) >= 0) {
        AVPacket* packet = av_packet_alloc();
        while (packet != nullptr && av_read_frame(context, packet) >= 0) {
            ++packets;
            av_packet_unref(packet);
        }
        av_packet_free(&packet);
    }
    avformat_close_input(&context);
    return packets;
}

/**
 * @brief 录制工具约定的"环境不可用"退出码。
 * @note 与 `tools/record_probe/main.cpp` 的头注释一一对应：0 正常、1 录制中途失败、
 *       2 参数错、3 环境不可用（没有桌面会话 / 抓屏或编码器起不来）。
 */
constexpr DWORD kEnvironmentUnavailable = 3;

/**
 * @brief 一个已启动的子进程，析构时确保不留下僵尸。
 */
class HydrocapChildProcess final {
public:
    /**
     * @brief 启动一个进程。
     * @param[in] commandLine 命令行（会被就地修改，因此传非 const 缓冲）。
     * @return true 表示启动成功。
     */
    bool start(std::wstring& commandLine)
    {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        if (CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &startup, &m_process)
            == FALSE) {
            return false;
        }
        m_started = true;
        return true;
    }

    /**
     * @brief 进程是否还在跑。
     * @return true 表示还没退出。
     */
    [[nodiscard]] bool running() const
    {
        if (!m_started) {
            return false;
        }
        DWORD code = 0;
        if (GetExitCodeProcess(m_process.hProcess, &code) == FALSE) {
            return false;
        }
        return code == STILL_ACTIVE;
    }

    /**
     * @brief 取退出码。
     * @return 退出码；仍在跑时返回 STILL_ACTIVE。
     */
    [[nodiscard]] DWORD exitCode() const
    {
        DWORD code = 0;
        if (m_started) {
            GetExitCodeProcess(m_process.hProcess, &code);
        }
        return code;
    }

    /**
     * @brief 强杀并等待退出。
     * @return true 表示已经结束（无论是被杀的还是自己退的）。
     */
    bool terminate()
    {
        if (!m_started) {
            return true;
        }
        if (running()) {
            TerminateProcess(m_process.hProcess, 1);
        }
        const DWORD waited = WaitForSingleObject(m_process.hProcess, 10'000);
        return waited == WAIT_OBJECT_0;
    }

    ~HydrocapChildProcess()
    {
        if (m_started) {
            if (running()) {
                TerminateProcess(m_process.hProcess, 1);
                WaitForSingleObject(m_process.hProcess, 5'000);
            }
            CloseHandle(m_process.hThread);
            CloseHandle(m_process.hProcess);
        }
    }

    HydrocapChildProcess() = default;
    HydrocapChildProcess(const HydrocapChildProcess&) = delete;
    HydrocapChildProcess& operator=(const HydrocapChildProcess&) = delete;

private:
    PROCESS_INFORMATION m_process{};
    bool m_started{false};
};

TEST(RecoverPartTest, AForceKilledRecordingLeavesAPlayablePart)
{
#if !defined(HYDROCAP_RECORD_PROBE_EXE)
    GTEST_SKIP() << "构建时没有提供录制工具路径（HYDROCAP_RECORD_PROBE_EXE）";
#else
    HydrocapTempDir dir;

    // 秒数给 60 只是兜底：测试会在一秒多之后强杀它，正常情况根本走不到 sleep 结束。
    std::wstring commandLine = L"\"" + widen(HYDROCAP_RECORD_PROBE_EXE) + L"\" \""
        + dir.path().wstring() + L"\" 60";

    HydrocapChildProcess child;
    ASSERT_TRUE(child.start(commandLine)) << "无法启动录制工具，GetLastError=" << GetLastError();

    // 等**至少一个包**写得出来再杀，而不是"睡 1.5 秒然后赌它已经写了"，也不是
    // "文件大小 > 0"——后者在 writeHeader 之后、第一个包之前就成立。
    // 子进程要加载整套 FFmpeg DLL、枚举显示器、初始化硬件编码器，冷启动的耗时随机器
    // 差得很远；固定 sleep 在慢机器上会得到一个空文件，然后用例报红——那测的是机器速度。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    fs::path part;
    bool hasPackets = false;
    while (std::chrono::steady_clock::now() < deadline) {
        part = findPartFile(dir.path());
        if (!part.empty() && countReadablePackets(part) > 0) {
            hasPackets = true;
            break;
        }
        if (!child.running()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }

    if (!hasPackets) {
        if (!child.running()) {
            // 自己退出了。**只有**约定的"环境不可用"码能跳过：以前一律当成"这台机器没有
            // 桌面"，结果 start 失败也返回同一个码，真实回归被安静地伪装成 SKIP。
            const DWORD exitCode = child.exitCode();
            ASSERT_EQ(exitCode, kEnvironmentUnavailable)
                << "录制工具在写出任何包之前就退出了，退出码 " << exitCode
                << "；只有 3（环境不可用）允许跳过，别的码都是真缺陷";
            GTEST_SKIP() << "录制工具报告环境不可用（退出码 " << exitCode
                         << "），这台机器可能没有可用的桌面会话或编码器";
        }
        FAIL() << "等了 20 秒还没写出一个可读的包，进程仍在运行（.part 是否存在："
               << std::boolalpha << !part.empty() << "）";
    }

    ASSERT_TRUE(child.terminate()) << "进程没能在 10 秒内结束";
    // 强杀 = 没有任何收尾机会：不 finalize、不 remux、不删文件。
    // 所以此刻磁盘上应该只有 `.part`，没有成品 mp4。
    part = findPartFile(dir.path());
    ASSERT_FALSE(part.empty()) << "强杀之后 .part 必须还在："
                                  "进程没有机会走任何清理路径，文件不该消失";
    // 杀之前已经读出过包，所以这里不该是空文件；留这一句是为了让失败信息直接指向
    // "文件被清空了"，而不是绕一圈到下面的"读不出包"。
    EXPECT_GT(fs::file_size(part), 0U) << "强杀之后 .part 变成了空文件";

    // 目录里不该有成品：收尾没跑过，mp4 也就没被生成。
    for (const auto& entry : fs::directory_iterator(dir.path())) {
        EXPECT_NE(entry.path().extension(), ".mp4")
            << "强杀之后不该出现成品文件：" << entry.path().string();
    }

    // 真正要证明的事：这个没人收尾的文件能被解封装器打开，并且读得出包。
    AVFormatContext* context = nullptr;
    const std::string utf8 = toUtf8(part);
    ASSERT_GE(avformat_open_input(&context, utf8.c_str(), nullptr, nullptr), 0)
        << "强杀留下的 .part 打不开，等于整段录制报废";
    ASSERT_GE(avformat_find_stream_info(context, nullptr), 0) << "读不出流信息";
    ASSERT_GE(context->nb_streams, 1U);
    EXPECT_EQ(context->streams[0]->codecpar->codec_type, AVMEDIA_TYPE_VIDEO);

    int packets = 0;
    std::int64_t lastPts = -1;
    bool monotonic = true;
    AVPacket* packet = av_packet_alloc();
    while (packet != nullptr && av_read_frame(context, packet) >= 0) {
        if (packet->pts >= 0) {
            monotonic = monotonic && packet->pts >= lastPts;
            lastPts = packet->pts;
        }
        ++packets;
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&context);

    EXPECT_GT(packets, 0) << "文件能打开但一个包都读不出来，等于不可播"
                             "（杀之前已经读出过包，所以这里为空说明尾部簇被写坏了）";
    EXPECT_TRUE(monotonic) << "包的时间戳必须单调：乱序说明簇被写坏了";
#endif
}

} // namespace
} // namespace hydrocap
