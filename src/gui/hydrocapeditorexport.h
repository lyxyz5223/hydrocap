#pragma once

/**
 * @file hydrocapeditorexport.h
 * @brief 剪辑器异步导出流水线（支持自定义帧率、画质档位与编码器偏好）。
 */

#include "gui/hydrocapeditormodel.h"
#include "media/hydrocapmediaengine.h"

#include <QSize>
#include <QString>

#include <atomic>

namespace hydrocap::gui::editor {

struct ExportRequest {
    Project project;
    qint64 start{0};
    qint64 end{0};
    QString path;
    QSize size;
    int fps{30};
    media::HydrocapExportOptions options;
};

[[nodiscard]] QString engineErrorText(const std::string& error, const QString& fallback);

[[nodiscard]] QString exportProject(const ExportRequest& request,
                                    const std::atomic_bool& cancelled,
                                    std::atomic_int& progress);

} // namespace hydrocap::gui::editor
