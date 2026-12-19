#pragma once

/**
 * @file fakemuxer.h
 * @brief 假封装器：记录收到的流与包，验证"编码器 → 封装器"的时序与失败传播。
 * @note 它也演示了封装器对模态无感：视频包、音频包走同一条 writePacket。
 */

#include "fake/fakeeventlog.h"
#include "hydrocap/port/ihydrocapmuxer.h"
#include "hydrocap/port/ihydrocapremuxer.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace hydrocap::test {

/**
 * @brief 封装器替身：只在内存里记账，不产生任何文件。
 */
class HydrocapFakeMuxer final : public port::IHydrocapMuxer {
public:
    /**
     * @brief 记录配置并进入打开状态。
     * @param[in] config 封装参数。
     * @return 首次调用返回 ok；重复调用返回 alreadyExists。
     * @note createFileOnOpen() 打开时，这里会真的按 config.path 建一个空文件。
     *       只给"验证收尾流程"的用例用：收尾要做改名/删除，没有文件就无从断言。
     */
    HydrocapStatus open(const port::HydrocapMuxerConfig& config) override
    {
        if (m_opened) {
            return HydrocapStatus{HydrocapErrorCode::AlreadyExists, "muxer already open"};
        }
        m_config = config;
        m_opened = true;
        if (m_createFileOnOpen && !config.path.empty()) {
            std::error_code error;
            std::filesystem::create_directories(config.path.parent_path(), error);
            // 内容无关紧要：替身只让"文件在不在"这条断言成立，不模拟容器格式。
            std::ofstream stream{config.path, std::ios::binary | std::ios::trunc};
            stream << "part";
        }
        record("mux:open");
        return HydrocapStatus{};
    }

    /**
     * @brief 记录一条流。
     * @param[in] parameters 编码器协商出的参数集。
     * @return 成功时携带流索引；未打开返回 failedPrecondition；参数非法返回 invalidArgument。
     */
    HydrocapResult<int> addStream(const media::HydrocapCodecParameters& parameters) override
    {
        if (!m_opened) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "muxer not open"};
        }
        if (m_headerWritten) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "header already written"};
        }
        if (!parameters.valid()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "invalid codec parameters"};
        }
        m_streams.push_back(parameters);
        record("mux:addStream");
        return static_cast<int>(m_streams.size()) - 1;
    }

    /**
     * @brief 标记文件头已写。
     * @return 没有流返回 failedPrecondition，否则 ok。
     */
    HydrocapStatus writeHeader() override
    {
        if (m_streams.empty()) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "no stream added"};
        }
        if (m_headerWritten) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "header already written"};
        }
        m_headerWritten = true;
        record("mux:writeHeader");
        return HydrocapStatus{};
    }

    /**
     * @brief 记录一个包，可被 failOnWrite() 强制失败。
     * @param[in] packet 编码包。
     * @return 未写头返回 failedPrecondition；模拟失败返回 muxFailed；否则 ok。
     */
    HydrocapStatus writePacket(const media::HydrocapEncodedPacket& packet) override
    {
        if (!m_headerWritten) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "header not written"};
        }
        if (m_finalized) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "already finalized"};
        }
        if (m_failOnWrite) {
            return HydrocapStatus{HydrocapErrorCode::MuxFailed, "simulated mux failure"};
        }
        // 契约的一部分：越界索引必须被挡住。替身也照做，否则契约测试在替身上永远是绿的。
        if (packet.streamIndex() < 0
            || static_cast<std::size_t>(packet.streamIndex()) >= m_streams.size()) {
            return HydrocapStatus{HydrocapErrorCode::InvalidArgument, "stream index out of range"};
        }
        m_packets.push_back(packet);
        if (m_threads != nullptr) {
            m_threads->insert(std::this_thread::get_id());
        }
        record("mux:writePacket");
        return HydrocapStatus{};
    }

    /**
     * @brief 标记已收尾，可被 failOnFinalize() 强制失败。
     * @return 未写头返回 failedPrecondition；模拟失败返回 muxFailed；否则 ok。
     */
    HydrocapStatus finalize() override
    {
        if (!m_headerWritten) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "nothing to finalize"};
        }
        if (m_finalized) {
            return HydrocapStatus{HydrocapErrorCode::FailedPrecondition, "already finalized"};
        }
        if (m_failOnFinalize) {
            return HydrocapStatus{HydrocapErrorCode::MuxFailed, "simulated trailer failure"};
        }
        m_finalized = true;
        record("mux:finalize");
        return HydrocapStatus{};
    }

    /**
     * @brief 标记已放弃，幂等。
     * @note 这里**刻意**只记账、不做"删不删文件"的判定：替身没有文件，删不删由真实现的
     *       m_trailerWritten 决定。想验证"finalize 失败后 abort 必须删文件"，
     *       只能在 tests/mux 里对 HydrocapLibavMuxer 测，用替身测不出这条。
     */
    void abort() noexcept override
    {
        record("mux:abort");
        m_aborted = true;
    }

    /**
     * @brief 让后续 writePacket 失败，用于验证错误能否沿链路穿回采集端。
     * @param[in] value true 表示开始失败。
     */
    void failOnWrite(bool value) noexcept { m_failOnWrite = value; }

    /**
     * @brief 让下一次 finalize 失败，用于验证收尾失败时会话是否放弃半成品。
     * @param[in] value true 表示开始失败。
     */
    void failOnFinalize(bool value) noexcept { m_failOnFinalize = value; }

    /**
     * @brief 收到的包。
     * @return 按写入顺序排列的包列表。
     */
    [[nodiscard]] const std::vector<media::HydrocapEncodedPacket>& packets() const noexcept
    {
        return m_packets;
    }

    /**
     * @brief 收到的流。
     * @return 按 addStream 顺序排列的参数集列表。
     */
    [[nodiscard]] const std::vector<media::HydrocapCodecParameters>& streams() const noexcept
    {
        return m_streams;
    }

    /**
     * @brief 是否已写文件头。
     * @return 标志位。
     */
    [[nodiscard]] bool headerWritten() const noexcept { return m_headerWritten; }

    /**
     * @brief 是否已收尾。
     * @return 标志位。
     */
    [[nodiscard]] bool finalized() const noexcept { return m_finalized; }

    /**
     * @brief 是否被放弃。
     * @return 标志位。
     */
    [[nodiscard]] bool aborted() const noexcept { return m_aborted; }

    /**
     * @brief 让 open() 真的创建一个空文件。
     * @param[in] value true 表示落盘，默认 false（只在内存里记账）。
     * @note 验证收尾流程（改名为成品、删除 `.part`、remux 失败后保留 `.part`）时必须打开：
     *       那些断言的对象是文件系统，替身不落盘就没有可断言的东西。
     */
    void setCreateFileOnOpen(bool value) noexcept { m_createFileOnOpen = value; }

    /**
     * @brief 最近一次收到的封装参数。
     * @return 配置的常引用，会话解析出的路径与容器都在里面。
     */
    [[nodiscard]] const port::HydrocapMuxerConfig& config() const noexcept { return m_config; }

    /**
     * @brief 让本对象把写包的线程记进一份外部集合。
     * @param[in] threads 目标集合，可为空；生命周期由调用方保证。
     * @note 会话必须有"封装器只被一条线程碰"的性质，而这条性质在包内容上看不出来——
     *       只有当写盘线程存在时它才成立。用外部集合而不是内部成员，是为了不改动
     *       那些只关心包内容的用例。
     */
    void setThreadLog(std::set<std::thread::id>* threads) noexcept { m_threads = threads; }

    /**
     * @brief 让本对象把生命周期事件写进一份外部日志。
     * @param[in] log 事件日志，可为空表示不记录；生命周期由调用方保证。
     * @note 与编码器替身共用同一份日志，才能断言"flush 在 finalize 之前"这种跨对象的顺序。
     *       事件名带 `mux:` 前缀：封装器的 open 与编码器的 open 同名，混在一起就分不清了。
     *       这份日志还会被写盘线程写（writePacket / finalize 都由它执行），必须线程安全。
     */
    void setEventLog(HydrocapEventLog* log) noexcept { m_log = log; }

private:
    /**
     * @brief 记录一条生命周期事件。
     * @param[in] event 事件名，带 `mux:` 前缀。
     */
    void record(const char* event) const noexcept
    {
        if (m_log != nullptr) {
            m_log->record(event);
        }
    }

    HydrocapEventLog* m_log{nullptr}; /**< 事件日志，可为空，由日志自己保证线程安全。 */
    std::set<std::thread::id>* m_threads{nullptr}; /**< 写包线程集合，可为空。 */
    bool m_createFileOnOpen{false}; /**< open() 是否真的建一个空文件，默认不建。 */
    bool m_opened{false};
    bool m_headerWritten{false};
    bool m_finalized{false};
    bool m_aborted{false};
    // 两个开关是原子量：会话的包现在由写盘线程交给封装器，而测试在另一条线程上翻开关。
    std::atomic<bool> m_failOnWrite{false};
    std::atomic<bool> m_failOnFinalize{false};
    port::HydrocapMuxerConfig m_config{}; /**< open() 收到的参数，测试用来查产物路径。 */
    std::vector<media::HydrocapCodecParameters> m_streams;
    std::vector<media::HydrocapEncodedPacket> m_packets;
};

/**
 * @brief 重封装的调用记录。
 * @note 为什么不直接让测试持有重封装器指针：会话在收尾结束时就把它销毁了，
 *       裸指针立刻悬空（第一次写这组用例时读到的就是未初始化内存）。
 *       记录由工厂持有，生命周期与 Harness 一致。
 */
struct HydrocapRemuxReport {
    int calls{0};                      /**< 被调用次数。 */
    port::HydrocapRemuxConfig config{};  /**< 最近一次请求。 */
};

/**
 * @brief 重封装器替身：记录"被调用过、参数是什么"，不搬任何字节。
 * @note 刻意不碰文件系统。真实现的核心是"把包原样搬过去"，用替身验不了那件事——
 *       它只负责证明**会话在正确的时机、用正确的路径**调了收尾，码流对不对由
 *       tests/mux 与 tests/session 的 e2e 用真实现回答。
 */
class HydrocapFakeRemuxer final : public port::IHydrocapRemuxer {
public:
    /**
     * @brief 记录本次请求。
     * @param[in] config 重封装参数。
     * @return 默认 ok；failOnRemux() 打开时返回 muxFailed。
     */
    HydrocapStatus remux(const port::HydrocapRemuxConfig& config) override
    {
        m_config = config;
        m_calls += 1;
        if (m_report != nullptr) {
            m_report->calls += 1;
            m_report->config = config;
        }
        record("mux:remux");
        if (m_rejectExisting) {
            // 模拟"另一个会话刚把成品写好了"：先把目标文件写出来，再返回 AlreadyExists。
            // 真实的重封装器在这个场合连打开都不做，所以这里也不动 source。
            std::ofstream occupied{config.target, std::ios::binary | std::ios::trunc};
            occupied << m_existingContent;
            m_existingContent.clear();
            return HydrocapStatus{HydrocapErrorCode::AlreadyExists,
                                "simulated: remux target already exists"};
        }
        if (m_fail) {
            return HydrocapStatus{HydrocapErrorCode::MuxFailed, "simulated remux failure"};
        }
        return HydrocapStatus{};
    }

    /**
     * @brief 让之后每次 remux 都失败。
     * @param[in] value true 表示开始失败。
     */
    void failOnRemux(bool value) noexcept { m_fail = value; }

    /**
     * @brief 让之后每次 remux 都"发现目标已被占用"。
     * @param[in] content 占位内容：会先写进 target，再返回 AlreadyExists。
     * @note 用来复现"同秒启动两个会话、A 先收尾"的场合：那时 target 里是 A 的成品，
     *       会话层**不许**碰它。替身不写这个文件就没法断言"有没有被删"。
     */
    void rejectWithExistingTarget(std::string content) noexcept
    {
        m_rejectExisting = true;
        m_existingContent = std::move(content);
    }

    /**
     * @brief 把调用记录写进外部对象。
     * @param[in] report 目标记录，可为空；生命周期由调用方（工厂）保证。
     */
    void setReport(HydrocapRemuxReport* report) noexcept { m_report = report; }

    /**
     * @brief 被调用的次数。
     * @return 次数；0 表示会话没有走 remux（例如目标本来就是 mkv）。
     */
    [[nodiscard]] int calls() const noexcept { return m_calls; }

    /**
     * @brief 最近一次请求。
     * @return 配置的常引用。
     */
    [[nodiscard]] const port::HydrocapRemuxConfig& lastConfig() const noexcept { return m_config; }

    /**
     * @brief 设置事件日志。
     * @param[in] log 与封装器共用的日志，可为空。
     */
    void setEventLog(HydrocapEventLog* log) noexcept { m_log = log; }

private:
    /**
     * @brief 记录一条生命周期事件。
     * @param[in] event 事件名。
     */
    void record(const char* event) const noexcept
    {
        if (m_log != nullptr) {
            m_log->record(event);
        }
    }

    HydrocapEventLog* m_log{nullptr};           /**< 事件日志，可为空。 */
    HydrocapRemuxReport* m_report{nullptr};     /**< 外部调用记录，可为空。 */
    bool m_fail{false};                       /**< 模拟失败开关。 */
    bool m_rejectExisting{false};             /**< 模拟"目标已被别人占用"。 */
    std::string m_existingContent;            /**< 占用时先写进目标的内容。 */
    int m_calls{0};                           /**< 被调用次数。 */
    port::HydrocapRemuxConfig m_config{};       /**< 最近一次请求。 */
};

} // namespace hydrocap::test
