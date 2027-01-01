#pragma once

/**
 * @file hydrocapeditorexport.h
 * @brief 剪辑器视频导出管线（结构拆分自 hydrocapeditorwindow.cpp）。
 */

#include "gui/hydrocapeditormodel.h"

#include <QSize>
#include <QString>

#include <atomic>
#include <string>

namespace hydrocap::gui::editor {

struct ExportRequest {
    Project project;
    qint64 start{0};
    qint64 end{0};
    QString path;
    QSize size;
};

QString engineErrorText(const std::string& error, const QString& fallback);
QString exportProject(const ExportRequest& request, const std::atomic_bool& cancelled,
                      std::atomic_int& progress);

} // namespace hydrocap::gui::editor
