#include "gui/hydrocapsubtitle.h"

#include <QRegularExpression>
#include <QStringList>

#include <algorithm>

namespace hydrocap::gui {
namespace {

QString two(int value)
{
    return QStringLiteral("%1").arg(value, 2, 10, QLatin1Char('0'));
}

} // namespace

QString formatSrtTimestamp(qint64 milliseconds)
{
    const qint64 clamped = std::max<qint64>(0, milliseconds);
    const qint64 hours = clamped / 3600000;
    const qint64 minutes = (clamped / 60000) % 60;
    const qint64 seconds = (clamped / 1000) % 60;
    const qint64 millis = clamped % 1000;
    return QStringLiteral("%1:%2:%3,%4")
        .arg(hours, 2, 10, QLatin1Char('0'))
        .arg(two(static_cast<int>(minutes)))
        .arg(two(static_cast<int>(seconds)))
        .arg(millis, 3, 10, QLatin1Char('0'));
}

qint64 parseSrtTimestamp(const QString& text)
{
    static const QRegularExpression pattern(
        QStringLiteral(R"(^\s*(\d+):(\d{1,2}):(\d{1,2})[,.](\d{1,3})\s*$)"));
    const QRegularExpressionMatch match = pattern.match(text);
    if (!match.hasMatch()) {
        return -1;
    }
    const qint64 hours = match.captured(1).toLongLong();
    const qint64 minutes = match.captured(2).toLongLong();
    const qint64 seconds = match.captured(3).toLongLong();
    QString fraction = match.captured(4);
    while (fraction.size() < 3) {
        fraction.append(QLatin1Char('0'));
    }
    return ((hours * 60 + minutes) * 60 + seconds) * 1000 + fraction.toLongLong();
}

QString renderSrt(const QVector<HydrocapSubtitleCue>& cues)
{
    QString out;
    int index = 1;
    for (const auto& cue : cues) {
        if (cue.text.trimmed().isEmpty() || cue.endMs <= cue.startMs) {
            continue;
        }
        out += QString::number(index++);
        out += QLatin1Char('\n');
        out += formatSrtTimestamp(cue.startMs);
        out += QStringLiteral(" --> ");
        out += formatSrtTimestamp(cue.endMs);
        out += QLatin1Char('\n');
        out += cue.text;
        out += QStringLiteral("\n\n");
    }
    return out;
}

QVector<HydrocapSubtitleCue> parseSrt(const QString& text, QString* error)
{
    if (error != nullptr) {
        error->clear();
    }
    QVector<HydrocapSubtitleCue> cues;
    QString normalized = text;
    if (normalized.startsWith(QChar(0xfeff))) {
        normalized.remove(0, 1);
    }
    normalized.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    normalized.replace(QLatin1Char('\r'), QLatin1Char('\n'));

    const QStringList lines = normalized.split(QLatin1Char('\n'));
    static const QRegularExpression timing(
        QStringLiteral(R"(^\s*(\d+:\d{1,2}:\d{1,2}[,.]\d{1,3})\s*-->\s*(\d+:\d{1,2}:\d{1,2}[,.]\d{1,3}))"));

    int line = 0;
    while (line < lines.size()) {
        if (lines[line].trimmed().isEmpty()) {
            ++line;
            continue;
        }
        // 序号行可有可无：有些工具导出的 SRT 省略了它。
        int timingLine = line;
        if (!lines[timingLine].contains(QStringLiteral("-->"))) {
            timingLine = line + 1;
        }
        if (timingLine >= lines.size()) {
            break;
        }
        const QRegularExpressionMatch match = timing.match(lines[timingLine]);
        if (!match.hasMatch()) {
            if (cues.isEmpty()) {
                if (error != nullptr) {
                    *error = QStringLiteral("第 %1 行不是合法的时间轴").arg(timingLine + 1);
                }
                return {};
            }
            ++line;
            continue;
        }

        HydrocapSubtitleCue cue;
        cue.startMs = parseSrtTimestamp(match.captured(1));
        cue.endMs = parseSrtTimestamp(match.captured(2));
        line = timingLine + 1;
        QStringList body;
        while (line < lines.size() && !lines[line].trimmed().isEmpty()) {
            body.append(lines[line]);
            ++line;
        }
        cue.text = body.join(QLatin1Char('\n')).trimmed();
        if (cue.startMs >= 0 && cue.endMs > cue.startMs) {
            cues.append(cue);
        }
    }

    if (cues.isEmpty() && error != nullptr) {
        *error = QStringLiteral("没有找到任何字幕条目");
    }
    return cues;
}

QString validateSubtitles(const QVector<HydrocapSubtitleCue>& cues)
{
    bool any = false;
    for (int i = 0; i < cues.size(); ++i) {
        const auto& cue = cues[i];
        if (cue.text.trimmed().isEmpty()) {
            continue;
        }
        any = true;
        if (cue.startMs < 0 || cue.endMs <= cue.startMs) {
            return QStringLiteral("第 %1 条的结束时间必须晚于开始时间").arg(i + 1);
        }
    }
    if (!any) {
        return QStringLiteral("至少需要一条有文字的字幕");
    }
    return {};
}

} // namespace hydrocap::gui
