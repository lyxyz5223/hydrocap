#pragma once

#include <QString>

#include <memory>

namespace hydrocap::logging {
class HydrocapLogSession;
}

namespace hydrocap::gui {

/**
 * @brief 管理 GUI 进程的共享日志会话及 Qt 消息桥接。
 *
 * 在主线程创建一次，先于窗口和运行时构造、晚于它们析构。原生崩溃捕获由入口单独安装。
 *
 * 日志文件位于系统应用配置目录下（Windows 为
 * %LOCALAPPDATA%/hydrocap/hydrocap/hydrocap-日期-时间-PID.log），启动时清理历史文件。
 * 安装时应已设置 QCoreApplication 的 applicationName / organizationName。
 */
class HydrocapLogging final {
public:
    explicit HydrocapLogging(QString directory = {});
    ~HydrocapLogging();
    HydrocapLogging(const HydrocapLogging&) = delete;
    HydrocapLogging& operator=(const HydrocapLogging&) = delete;

    /** @return 供原生崩溃捕获使用的目标路径。 */
    const QString& logPath() const noexcept { return m_logPath; }

private:
    QString m_logPath;
    std::unique_ptr<logging::HydrocapLogSession> m_session;
};

} // namespace hydrocap::gui
