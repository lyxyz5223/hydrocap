#include "gui/hydrocapeditorexport.h"

#include "gui/hydrocapeditorrenderer.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QTemporaryDir>

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace hydrocap::gui::editor {

QString engineErrorText(const std::string& error, const QString& fallback)
{
    const QString detail = QString::fromStdString(error).trimmed();
    return detail.isEmpty() ? fallback : detail;
}

QString exportProject(const ExportRequest& request, const std::atomic_bool& cancelled,
                      std::atomic_int& progress)
{
    const int targetFps = std::clamp(request.fps, 1, 120);
    qInfo().noquote() << "[editor] 导出线程开始 path=" << request.path
                      << "range=" << request.start << "-" << request.end
                      << "size=" << request.size << "fps=" << targetFps
                      << "clips=" << request.project.clips.size();
    const QFileInfo destination(request.path);
    QTemporaryDir temp(destination.absoluteDir().filePath(QStringLiteral(".hydrocap-export-XXXXXX")));
    if (!temp.isValid() || destination.exists()) {
        return QObject::tr("目标文件已存在或目录不可写。");
    }
    const QString output = temp.filePath(destination.fileName());
    QList<Hit> slices;
    std::vector<media::HydrocapAudioSlice> audioSlices;
    for (qint64 time = request.start; time < request.end;) {
        auto hit = request.project.at(time);
        if (hit.slice.length <= 0) {
            hit = {};
            hit.timelineStart = time;
            const qint64 next = std::max(time + 1, request.project.nextClipStart(time));
            hit.slice.length = std::min(next - time, request.end - time);
        } else {
            const qint64 offset = time - hit.timelineStart;
            hit.timelineStart = time;
            hit.slice.in += offset;
            hit.slice.length = std::min(hit.slice.length - offset, request.end - time);
        }
        if (hit.slice.length <= 0) {
            return QObject::tr("导出区间超出了素材。");
        }
        const qint64 framesBefore = ((time - request.start) * targetFps + 999) / 1000;
        const qint64 framesAfter =
            ((time + hit.slice.length - request.start) * targetFps + 999) / 1000;
        const qint64 sliceFrames = std::max<qint64>(1, framesAfter - framesBefore);
        media::HydrocapAudioSlice audio;
        if (hit.slice.asset.audio && !hit.slice.asset.path.isEmpty()) {
            audio.path = hit.slice.asset.path.toStdString();
        }
        audio.startSeconds = hit.slice.in / 1000.0;
        audio.durationSeconds = sliceFrames / double(targetFps);
        audioSlices.push_back(std::move(audio));
        time += hit.slice.length;
        slices.append(hit);
    }
    const QString suffix = destination.suffix().toLower();
    const media::HydrocapExportFormat format = suffix == QStringLiteral("webm")
        ? media::HydrocapExportFormat::WebM
        : suffix == QStringLiteral("mkv") ? media::HydrocapExportFormat::Mkv
                                          : media::HydrocapExportFormat::Mp4;
    media::HydrocapMediaExportSession session;
    std::string error;
    if (!session.open(output.toStdString(), format, request.size.width(), request.size.height(),
                      targetFps, audioSlices, request.options, &error)) {
        return engineErrorText(error, QObject::tr("无法启动视频编码器。"));
    }
    const auto fail = [&session, &output](const QString& message) {
        session.abort();
        QFile::remove(output);
        return message;
    };
    qint64 frame = 0;
    for (const auto& hit : slices) {
        if (cancelled.load()) {
            return fail(QObject::tr("已取消导出。"));
        }
        QImage image;
        const bool gap = hit.slice.asset.path.isEmpty();
        const bool imageAsset = !gap && hit.slice.asset.image;
        const bool videoAsset = !gap && !imageAsset;
        std::unique_ptr<media::HydrocapMediaDecoder> decoder;
        QSize decodeSize;
        if (videoAsset) {
            decodeSize = hit.slice.asset.videoSize.isValid()
                ? hit.slice.asset.videoSize.scaled(request.size, Qt::KeepAspectRatio)
                : request.size;
            decodeSize = QSize(std::max(2, decodeSize.width() & ~1),
                               std::max(2, decodeSize.height() & ~1));
            decoder = std::make_unique<media::HydrocapMediaDecoder>();
            if (!decoder->open(hit.slice.asset.path.toStdString(), decodeSize.width(),
                               decodeSize.height(), targetFps, hit.slice.in / 1000.0, &error)) {
                return fail(QObject::tr("素材解码失败：%1")
                                .arg(engineErrorText(error, QObject::tr("无法读取视频素材。"))));
            }
        } else if (gap) {
            image = QImage(request.size, QImage::Format_RGB32);
            image.fill(Qt::black);
        } else {
            QImageReader reader(hit.slice.asset.path);
            reader.setAutoTransform(true);
            image = reader.read();
            if (image.isNull()) {
                return fail(QObject::tr("无法读取图片素材。"));
            }
        }
        const qint64 endFrame =
            ((hit.timelineStart + hit.slice.length - request.start) * targetFps + 999) / 1000;
        while (frame < endFrame) {
            if (cancelled.load()) {
                return fail(QObject::tr("已取消导出。"));
            }
            if (videoAsset) {
                media::HydrocapBgraFrame decoded;
                const auto result = decoder->read(decoded, &error);
                if (result == media::HydrocapMediaDecoder::ReadResult::Error) {
                    return fail(QObject::tr("素材解码失败：%1")
                                    .arg(engineErrorText(error, QObject::tr("无法解码素材。"))));
                }
                if (result == media::HydrocapMediaDecoder::ReadResult::Frame && decoded.width > 0
                    && decoded.height > 0
                    && decoded.pixels.size() >= std::size_t(decoded.width) * decoded.height * 4) {
                    image = QImage(reinterpret_cast<const uchar*>(decoded.pixels.data()),
                                   decoded.width, decoded.height, decoded.width * 4,
                                   QImage::Format_ARGB32).copy();
                } else if (image.isNull()) {
                    return fail(QObject::tr("素材解码失败：素材帧不足。"));
                }
            }
            QImage rendered = renderFrame(image, request.project,
                                          request.start + frame * 1000 / targetFps, request.size);
            if (rendered.isNull()) {
                return fail(QObject::tr("无法渲染视频帧。"));
            }
            if (rendered.format() != QImage::Format_RGB32) {
                rendered = rendered.convertToFormat(QImage::Format_RGB32);
            }
            media::HydrocapBgraFrame bgra;
            bgra.width = rendered.width();
            bgra.height = rendered.height();
            bgra.pixels.resize(std::size_t(bgra.width) * bgra.height * 4);
            const qsizetype rowBytes = bgra.width * 4;
            for (int y = 0; y < bgra.height; ++y) {
                std::memcpy(bgra.pixels.data() + std::size_t(y) * rowBytes, rendered.constScanLine(y),
                            std::size_t(rowBytes));
            }
            if (!session.writeFrame(bgra, &error)) {
                return fail(QObject::tr("视频编码失败：%1")
                                .arg(engineErrorText(error, QObject::tr("无法写入视频帧。"))));
            }
            ++frame;
            const qint64 total = std::max<qint64>(1, (request.end - request.start) * targetFps);
            progress.store(int(std::min<qint64>(99, frame * 100000 / total)));
        }
    }
    if (cancelled.load()) {
        return fail(QObject::tr("已取消导出。"));
    }
    if (!session.finish(&error)) {
        return fail(QObject::tr("视频编码失败：%1")
                        .arg(engineErrorText(error, QObject::tr("无法完成导出。"))));
    }
    if (cancelled.load()) {
        QFile::remove(output);
        return QObject::tr("已取消导出。");
    }
    if (!QFile::rename(output, request.path)) {
        return QObject::tr("无法保存导出文件。");
    }
    qInfo().noquote() << "[editor] 导出线程完成 path=" << request.path
                      << "frames=" << frame << "fps=" << targetFps;
    return {};
}

} // namespace hydrocap::gui::editor
