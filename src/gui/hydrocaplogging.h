#pragma once

#include <QString>

namespace hydrocap::gui {

/**
 * @brief 应用运行日志与崩溃捕获的安装入口。
 *
 * 安装后：
 *   * 所有 qDebug / qInfo / qWarning / qCritical / qFatal 同时写入日志文件；
 *   * 未处理异常、std::terminate、致命信号会往同一个文件追加崩溃报告和调用栈。
 *
 * 日志文件位于系统应用配置目录下（Windows 为
 * %LOCALAPPDATA%/hydrocap/hydrocap/hydrocap-日期-时间-PID.log），保留最近 30 个。
 * 安装时应已设置 QCoreApplication 的 applicationName / organizationName。
 */
class HydrocapLogging final {
public:
    HydrocapLogging() = delete;

    /** @brief 安装日志处理器与崩溃捕获；重复调用只生效一次。 */
    static void install();

    /** @return 当前日志文件的完整路径；未安装或无法创建时为空。 */
    static QString logPath();
};

} // namespace hydrocap::gui
