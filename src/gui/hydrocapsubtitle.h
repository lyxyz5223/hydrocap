#pragma once

/**
 * @file hydrocapsubtitle.h
 * @brief 字幕的纯数据模型：时间轴、SRT 读写与合法性检查。
 * @note 这一层不碰界面也不碰 FFmpeg：烧录/识别由 `HydrocapFfmpegRunner` 在进程内调用
 *       libavfilter，这里只负责"用户在表格里改的那几行"怎么变成一份合法的 SRT。
 */

#include <QString>
#include <QVector>

namespace hydrocap::gui {

/** @brief 一条字幕。 */
struct HydrocapSubtitleCue {
    qint64 startMs{0}; /**< 起始毫秒。 */
    qint64 endMs{0};   /**< 结束毫秒，必须大于起始。 */
    QString text;      /**< 可含换行；空文本的条目导出时会被丢掉。 */
};

/** @brief 把毫秒格式化成 SRT 时间戳 `HH:MM:SS,mmm`。 */
[[nodiscard]] QString formatSrtTimestamp(qint64 milliseconds);

/** @brief 解析 `HH:MM:SS,mmm` / `HH:MM:SS.mmm`，失败返回 -1。 */
[[nodiscard]] qint64 parseSrtTimestamp(const QString& text);

/** @brief 按 SRT 规范渲染；空文本/非正时长的条目会被跳过并按顺序重新编号。 */
[[nodiscard]] QString renderSrt(const QVector<HydrocapSubtitleCue>& cues);

/**
 * @brief 解析 SRT。
 * @param[in]  text  文件内容（允许 UTF-8 BOM、CRLF）。
 * @param[out] error 失败原因；成功时清空。
 * @return 解析出的条目；格式完全不对时返回空并写 error。
 */
[[nodiscard]] QVector<HydrocapSubtitleCue> parseSrt(const QString& text, QString* error = nullptr);

/**
 * @brief 检查能否烧录。
 * @return 空字符串表示可以；否则是给用户看的第一条问题。
 */
[[nodiscard]] QString validateSubtitles(const QVector<HydrocapSubtitleCue>& cues);

} // namespace hydrocap::gui
