#pragma once

/**
 * @file hydrocaptestffmpeg.h
 * @brief 测试夹具专用：定位外部 ffmpeg.exe 用来生成/校验测试素材。
 * @note 产品代码不再调用外部 ffmpeg.exe / ffprobe.exe；这里只服务于测试准备。
 */

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QString>

namespace hydrocap::test {

inline QString resolveFfmpegExecutable()
{
    const QString fromEnv = qEnvironmentVariable("HYDROCAP_FFMPEG_EXE");
    if (!fromEnv.isEmpty() && QFileInfo::exists(fromEnv)) {
        return QFileInfo(fromEnv).absoluteFilePath();
    }
    const QString bundled = QDir(QCoreApplication::applicationDirPath())
                                .filePath(QStringLiteral("tools/ffmpeg/ffmpeg.exe"));
    if (QFileInfo::exists(bundled)) {
        return bundled;
    }
    return QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
}

} // namespace hydrocap::test
