#pragma once

#include <QString>

namespace hydrocap::gui {

/**
 * 仅由应用入口安装一次。预先创建事件与独立报告线程；崩溃时由报告线程把原生报告直接追加到
 * path 指向的日志文件，不依赖正常日志队列，也不在故障线程上申请内存或做符号化。
 * 调用栈只保留原始地址与模块基址/偏移，需用对应 PDB 离线还原函数名和行号。
 */
void installCrashHandlers(const QString& path);

/**
 * 在 Qt 调用 abort 之前调用：把 qFatal 消息安全转换为 UTF-8（不切断 UTF-16 代理对）并交给
 * 报告线程，等待报告写入完成后返回，保留 qFatal 的消息和当前调用栈。
 */
void reportQtFatal(const QString& message) noexcept;

} // namespace hydrocap::gui
