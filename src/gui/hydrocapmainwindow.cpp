#include "gui/hydrocapmainwindow.h"
#include "hydrocapiconbutton.h"

#include "gui/hydrocapcolorswatch.h"
#include "gui/hydrocapclickoverlay.h"
#include "gui/hydrocapcountdownoverlay.h"
#include "gui/hydrocapfloatingbar.h"
#include "gui/hydrocapframegrabber.h"
#include "gui/hydrocapicons.h"
#include "gui/hydrocapplayerpage.h"
#include "gui/hydrocapresolutionrow.h"
#include "gui/hydrocapsessioncontroller.h"
#include "gui/hydrocapsettings.h"
#include "gui/hydrocapsettingsdialog.h"
#include "gui/hydrocaptaskbar.h"
#include "gui/hydrocapwindowband.h"
#include "gui/hydrocapwindowcandidates.h"
#include "gui/hydrocapwindowpickerdialog.h"
#include "gui/hydrocapwindowpickeroverlay.h"
#include "gui/hydrocapregionframeoverlay.h"
#include "gui/hydrocapregionselector.h"
#include "gui/hydrocapscreengeometry.h"
#include "gui/hydrocapscreenshoteditor.h"
#include "gui/hydrocapscreenshotpin.h"
#include "gui/hydrocapsegmentedbuttons.h"
#include "runtime/hydrocapruntime.h"
#include "capture/hydrocapdesktopvideosource.h"
#include "preview/hydrocappreview.h"
#include "preview/hydrocappreviewcpu.h"
#include "preview/hydrocappreviewd3d11.h"

#include "capture/hydrocapmousehook.h"
#include "capture/hydrocapwindowgrabber.h"
#include "logging/hydrocaplog.h"

#include <windows.h>

#include <QAction>
#include <QApplication>
#include <QKeySequence>
#include <QCheckBox>
#include <QColor>
#include <QCloseEvent>
#include "hydrocapcombobox.h"
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QCursor>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontComboBox>
#include <QFormLayout>
#include <QCameraDevice>
#include <QVideoFrameFormat>
#include <QDoubleSpinBox>
#include <QMediaDevices>
#include <QFutureWatcher>
#include <QFrame>
#include <QDialogButtonBox>
#include <QDialog>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QGuiApplication>
#include <QHash>
#include <QHideEvent>
#include <QMimeData>
#include <QIcon>
#include <QHBoxLayout>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLineF>
#include <QMenu>
#include <QMenuBar>
#include "hydrocaperrornotice.h"
#include <QGridLayout>
#include <QMessageBox>
#include <QMouseEvent>
#include <QMetaObject>
#include <QMutex>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPolygonF>
#include <QPixmap>
#include <QPushButton>
#include <QProgressBar>
#include "hydrocap/media/hydrocapaudioframe.h"
#include <QScreen>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSharedPointer>
#include <QSlider>
#include <QSpinBox>
#include <QDockWidget>
#include <QListWidget>
#include <QStyledItemDelegate>
#include <QFontMetrics>
#include <QSystemTrayIcon>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <optional>
#include <utility>
#include <numbers>
#include <vector>
#include <functional>
#include <QThread>
#include <QToolButton>
#include <QProcess>
#include <QUrl>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>
#include <QVariant>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <limits>
#include <utility>

namespace hydrocap::gui {
namespace {

constexpr int kPreviewFrameRate = 60;
constexpr int kPreviewIntervalMs = 1000 / kPreviewFrameRate;
constexpr int kPreviewVisibilityIntervalMs = 120;
constexpr int kScreenshotHotkey = 101;
constexpr int kRecordingHotkey = 102;

class SourceAudioMeter final : public port::IHydrocapAudioFrameSink {
public:
    HydrocapStatus onAudioFrame(const media::HydrocapAudioFrame& frame) override
    {
        if (!frame.valid()) {
            return {};
        }
        using Format = media::HydrocapSampleFormat;
        const auto scan = [&]<class T>(double divisor, double center = 0.0) {
            double peak = 0;
            for (std::size_t i = 0; i < frame.byteSize(); i += sizeof(T)) {
                T value;
                std::memcpy(&value, frame.data() + i, sizeof(T));
                peak = std::max(peak, std::abs((double(value) - center) / divisor));
            }
            return peak;
        };
        double peak = 0;
        switch (frame.format().sampleFormat) {
        case Format::U8: peak = scan.operator()<std::uint8_t>(128, 128); break;
        case Format::S16: peak = scan.operator()<std::int16_t>(32768); break;
        case Format::S32: peak = scan.operator()<std::int32_t>(2147483648.0); break;
        case Format::F32: peak = scan.operator()<float>(1); break;
        case Format::F64: peak = scan.operator()<double>(1); break;
        case Format::S24: break;
        }
        const auto value = qRound(std::min(peak, 1.0) * 100);
        auto previous = m_peak.load(std::memory_order_relaxed);
        while (value > previous && !m_peak.compare_exchange_weak(previous, value, std::memory_order_relaxed)) {}
        return {};
    }

    int readPeak() { return m_peak.exchange(0, std::memory_order_relaxed); }

private:
    std::atomic<int> m_peak{0};
};

struct CaptureHotkey {
    UINT key{0};
    UINT modifiers{0};
    bool operator==(const CaptureHotkey&) const = default;
};

std::optional<CaptureHotkey> parseCaptureHotkey(const QString& text)
{
    if (text.isEmpty()) {
        return CaptureHotkey{};
    }
    const auto sequence = QKeySequence::fromString(text, QKeySequence::PortableText);
    if (sequence.count() != 1) {
        return std::nullopt;
    }
    const auto combination = sequence[0];
    const auto modifiers = combination.keyboardModifiers();
    const int key = combination.key();
    UINT virtualKey = 0;
    if ((key >= Qt::Key_A && key <= Qt::Key_Z) || (key >= Qt::Key_0 && key <= Qt::Key_9)) {
        virtualKey = key;
    } else if (key >= Qt::Key_F1 && key <= Qt::Key_F24) {
        virtualKey = VK_F1 + key - Qt::Key_F1;
    }
    const auto supported = Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier | Qt::MetaModifier;
    if (!virtualKey || !modifiers || (modifiers & ~supported)) {
        return std::nullopt;
    }
    UINT flags = 0;
    if (modifiers.testFlag(Qt::ControlModifier)) flags |= MOD_CONTROL;
    if (modifiers.testFlag(Qt::AltModifier)) flags |= MOD_ALT;
    if (modifiers.testFlag(Qt::ShiftModifier)) flags |= MOD_SHIFT;
    if (modifiers.testFlag(Qt::MetaModifier)) flags |= MOD_WIN;
    return CaptureHotkey{virtualKey, flags};
}

bool registerCaptureHotkey(HWND window, int id, const QString& text)
{
    const auto shortcut = parseCaptureHotkey(text);
    return shortcut && (!shortcut->key || !window
        || RegisterHotKey(window, id, shortcut->modifiers | MOD_NOREPEAT, shortcut->key));
}

QDoubleSpinBox* placementPercent(QFormLayout& form, const QString& label, const QString& name,
                                  double value, double minimum, double maximum, QWidget* parent)
{
    auto* box = new QDoubleSpinBox(parent);
    box->setObjectName(name);
    box->setRange(minimum, maximum);
    box->setDecimals(2);
    box->setSuffix(QStringLiteral(" %"));
    box->setValue(value * 100);
    form.addRow(label, box);
    return box;
}

QString audioProcessPath(DWORD pid)
{
    const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return {};
    }
    std::wstring path(32768, L'\0');
    DWORD length = static_cast<DWORD>(path.size());
    const bool ok = QueryFullProcessImageNameW(process, 0, path.data(), &length);
    CloseHandle(process);
    return ok ? QString::fromWCharArray(path.data(), length) : QString();
}

void applyAudioSelection(config::HydrocapAudioTrackConfig& track, const QString& device,
                         const QString& processPath)
{
    if (track.loopback && device.startsWith(QStringLiteral("app:"))) {
        track.loopbackProcessId = device.mid(4).toUInt();
        track.loopbackProcessPath = processPath.toStdString();
        if (track.loopbackProcessId == 0) {
            track.deviceId = device.toStdString();
        }
    } else {
        track.deviceId = device.toStdString();
    }
}

HydrocapSourceAppearance loadAppearance(const QJsonObject& json)
{
    HydrocapSourceAppearance result;
    result.opacity = std::clamp(json.value(QStringLiteral("opacity")).toDouble(1), 0.0, 1.0);
    result.fit = static_cast<HydrocapImageFit>(std::clamp(json.value(QStringLiteral("fit")).toInt(), 0, 2));
    result.frameAspect = std::clamp(json.value(QStringLiteral("frameAspect")).toDouble(), 0.0, 4.0);
    const auto crop = json.value(QStringLiteral("crop")).toArray();
    if (crop.size() == 4) {
        const auto inset = [&](int index) { return std::clamp(crop[index].toDouble(), 0.0, 0.49); };
        result.crop = QRectF(0, 0, 1, 1).adjusted(inset(0), inset(1), -inset(2), -inset(3));
    }
    result.fontPixels = std::clamp(json.value(QStringLiteral("fontPixels")).toInt(48), 8, 144);
    const auto alignment = json.value(QStringLiteral("alignment")).toInt();
    result.alignment = alignment == 1 ? Qt::AlignHCenter : alignment == 2 ? Qt::AlignRight : Qt::AlignLeft;
    result.lineHeight = std::clamp(json.value(QStringLiteral("lineHeight")).toDouble(1), 0.75, 3.0);
    const QColor background(json.value(QStringLiteral("backgroundColor")).toString());
    if (background.isValid()) {
        result.backgroundColor = background;
    }
    return result;
}

QJsonObject saveAppearance(const HydrocapSourceAppearance& appearance)
{
    return {{QStringLiteral("opacity"), appearance.opacity},
            {QStringLiteral("fit"), static_cast<int>(appearance.fit)},
            {QStringLiteral("frameAspect"), appearance.frameAspect},
            {QStringLiteral("crop"), QJsonArray{appearance.crop.left(), appearance.crop.top(),
                                                1 - appearance.crop.right(), 1 - appearance.crop.bottom()}},
            {QStringLiteral("fontPixels"), appearance.fontPixels},
            {QStringLiteral("alignment"), appearance.alignment == Qt::AlignHCenter ? 1
                : appearance.alignment == Qt::AlignRight ? 2 : 0},
            {QStringLiteral("lineHeight"), appearance.lineHeight},
            {QStringLiteral("backgroundColor"), appearance.backgroundColor.name(QColor::HexArgb)}};
}

std::function<void()> addImageAppearanceFields(QFormLayout& form, QWidget& parent,
                                               HydrocapSourceAppearance& appearance, bool opacity,
                                               bool fitEnabled = true)
{
    auto* fit = new HydrocapComboBox(&parent);
    for (const auto& text : {QObject::tr("拉伸"), QObject::tr("等比适应"), QObject::tr("等比填充")}) {
        fit->addItem(text);
    }
    fit->setCurrentIndex(static_cast<int>(appearance.fit));
    if (fitEnabled) {
        form.addRow(QObject::tr("填充方式"), fit);
    } else {
        fit->hide();
    }
    auto* left = placementPercent(form, QObject::tr("左侧裁剪"), {}, appearance.crop.left(), 0, 49, &parent);
    auto* top = placementPercent(form, QObject::tr("上侧裁剪"), {}, appearance.crop.top(), 0, 49, &parent);
    auto* right = placementPercent(form, QObject::tr("右侧裁剪"), {}, 1 - appearance.crop.right(), 0, 49, &parent);
    auto* bottom = placementPercent(form, QObject::tr("下侧裁剪"), {}, 1 - appearance.crop.bottom(), 0, 49, &parent);
    auto* alpha = opacity ? placementPercent(form, QObject::tr("不透明度"), {},
                                              appearance.opacity, 0, 100, &parent) : nullptr;
    QComboBox* aspect = nullptr;
    if (opacity) {
        aspect = new HydrocapComboBox(&parent);
        aspect->addItem(QObject::tr("原始比例"), 0.0);
        aspect->addItem(QStringLiteral("16:9"), 16.0 / 9);
        aspect->addItem(QStringLiteral("4:3"), 4.0 / 3);
        aspect->addItem(QStringLiteral("1:1"), 1.0);
        aspect->addItem(QStringLiteral("9:16"), 9.0 / 16);
        aspect->setCurrentIndex(std::max(0, aspect->findData(appearance.frameAspect)));
        form.addRow(QObject::tr("画框比例"), aspect);
    }
    return [&, fit, left, top, right, bottom, alpha, aspect] {
        appearance.fit = static_cast<HydrocapImageFit>(fit->currentIndex());
        appearance.crop = QRectF(0, 0, 1, 1).adjusted(left->value() / 100, top->value() / 100,
                                                     -right->value() / 100, -bottom->value() / 100);
        if (alpha) {
            appearance.opacity = alpha->value() / 100;
        }
        if (aspect) {
            appearance.frameAspect = aspect->currentData().toDouble();
        }
    };
}

class RecordingButton final : public HydrocapIconButton
{
public:
    using HydrocapIconButton::HydrocapIconButton;
    static constexpr int recordIconSize = 44;
};

HydrocapRecordingSettings withSharedRecordingSettings(HydrocapRecordingSettings sources,
                                                     const HydrocapRecordingSettings& shared)
{
    sources.recordInputActivity = shared.recordInputActivity;
    sources.frameRate = shared.frameRate;
    sources.resolutionWidth = shared.resolutionWidth;
    sources.resolutionHeight = shared.resolutionHeight;
    sources.quality = shared.quality;
    sources.bitrateKbps = shared.bitrateKbps;
    sources.queueMemoryLimitMb = shared.queueMemoryLimitMb;
    sources.encoderPreference = shared.encoderPreference;
    sources.directory = shared.directory;
    sources.screenshotShortcut = shared.screenshotShortcut;
    sources.recordingShortcut = shared.recordingShortcut;
    sources.inputActivityShortcut = shared.inputActivityShortcut;
    sources.nameTemplate = shared.nameTemplate;
    sources.container = shared.container;
    sources.countdownSeconds = shared.countdownSeconds;
    sources.countdownBackground = shared.countdownBackground;
    sources.minimizeMode = shared.minimizeMode;
    sources.floatingBarHighBand = shared.floatingBarHighBand;
    sources.advancedMode = shared.advancedMode;
    sources.inheritFullSources = shared.inheritFullSources;
    sources.fullSourceLayers = shared.fullSourceLayers;
    sources.fullSourcePositions = shared.fullSourcePositions;
    sources.fullSourceProperties = shared.fullSourceProperties;
    sources.fullHiddenSources = shared.fullHiddenSources;
    sources.fullLockedSources = shared.fullLockedSources;
    sources.fullScreenPlacement = shared.fullScreenPlacement;
    sources.previewSnapping = shared.previewSnapping;
    sources.previewOverlapSnapping = shared.previewOverlapSnapping;
    sources.previewBackend = shared.previewBackend;
    sources.fullDrawingEnabled = shared.fullDrawingEnabled;
    sources.fullDrawingStrokes = shared.fullDrawingStrokes;
    sources.fullScreenEnabled = shared.fullScreenEnabled;
    sources.fullSourceOrder = shared.fullSourceOrder;
    return sources;
}

constexpr qreal kSnapDistance = 8.0;
constexpr qreal kRotationSnapStep = 15.0;
constexpr qreal kRotationSnapTolerance = 3.0;

struct PreviewSnapGuides {
    QList<QLineF> lines;
    std::optional<qreal> angle;
    bool operator==(const PreviewSnapGuides&) const = default;
};

void appendSnapGuides(PreviewSnapGuides& guides, const QRectF& bounds, const QRectF& reference,
                      const QRectF& canvas, bool horizontalAxis = true, bool verticalAxis = true)
{
    const auto matches = [](qreal guide, const std::array<qreal, 3>& coordinates) {
        return std::any_of(coordinates.begin(), coordinates.end(),
                           [guide](qreal value) { return std::abs(value - guide) < 0.001; });
    };
    if (horizontalAxis) {
        for (const auto x : {reference.left(), reference.center().x(), reference.right()}) {
            if (matches(x, {bounds.left(), bounds.center().x(), bounds.right()})) {
                const QLineF line(x, canvas.top(), x, canvas.bottom());
                if (!guides.lines.contains(line)) guides.lines.append(line);
            }
        }
    }
    if (verticalAxis) {
        for (const auto y : {reference.top(), reference.center().y(), reference.bottom()}) {
            if (matches(y, {bounds.top(), bounds.center().y(), bounds.bottom()})) {
                const QLineF line(canvas.left(), y, canvas.right(), y);
                if (!guides.lines.contains(line)) guides.lines.append(line);
            }
        }
    }
}

qreal nearestSnap(std::array<qreal, 3> moving, std::array<qreal, 3> guides)
{
    qreal delta = kSnapDistance;
    for (const qreal from : moving) {
        for (const qreal to : guides) {
            if (std::abs(to - from) < std::abs(delta)) {
                delta = to - from;
            }
        }
    }
    return std::abs(delta) < kSnapDistance ? delta : 0.0;
}

QPointF snapOffset(const QRectF& bounds, const QRectF& canvas)
{
    return {nearestSnap({bounds.left(), bounds.center().x(), bounds.right()},
                        {canvas.left(), canvas.center().x(), canvas.right()}),
            nearestSnap({bounds.top(), bounds.center().y(), bounds.bottom()},
                        {canvas.top(), canvas.center().y(), canvas.bottom()})};
}

struct ModuleSnap {
    QPointF offset;
    QRectF target;
};

QList<ModuleSnap> moduleSnapOffsets(const QRectF& bounds, const QList<QRectF>& targets)
{
    QList<ModuleSnap> candidates;
    for (const auto& target : targets) {
        const auto offset = snapOffset(bounds, target);
        if (!offset.isNull()) candidates.append({offset, target});
        if (offset.x() != 0 && offset.y() != 0) {
            candidates.append({{offset.x(), 0}, target});
            candidates.append({{0, offset.y()}, target});
        }
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const ModuleSnap& a, const ModuleSnap& b) {
        const auto axes = [](const QPointF& p) { return int(p.x() != 0) + int(p.y() != 0); };
        if (axes(a.offset) != axes(b.offset)) return axes(a.offset) > axes(b.offset);
        return QPointF::dotProduct(a.offset, a.offset) < QPointF::dotProduct(b.offset, b.offset);
    });
    return candidates;
}

bool snapAllowed(const QRectF& before, const QRectF& after, const QRectF& reference,
                 const QList<QRectF>& targets, bool allowOverlap)
{
    const auto overlaps = [](const QRectF& box, const QRectF& target) {
        const auto intersection = box.intersected(target);
        return intersection.width() > 0.001 && intersection.height() > 0.001;
    };
    return allowOverlap || (!overlaps(after, reference)
        && (before == after || std::none_of(targets.cbegin(), targets.cend(), [&](const QRectF& target) {
            return overlaps(after, target) && !overlaps(before, target);
        })));
}

QPointF moveSnap(const QRectF& bounds, const QRectF& canvas, const QList<QRectF>& targets,
                 bool allowOverlap, PreviewSnapGuides& guides)
{
    auto canvasOffset = snapOffset(bounds, canvas);
    if (!snapAllowed(bounds, bounds.translated(canvasOffset), {}, targets, allowOverlap)) canvasOffset = {};
    for (const auto& candidate : moduleSnapOffsets(bounds.translated(canvasOffset), targets)) {
        const auto& offset = candidate.offset;
        const QPointF combined(canvasOffset.x() != 0 ? canvasOffset.x() : offset.x(),
                               canvasOffset.y() != 0 ? canvasOffset.y() : offset.y());
        if (combined != canvasOffset && snapAllowed(bounds, bounds.translated(combined), candidate.target,
                                                    targets, allowOverlap)) {
            const auto aligned = bounds.translated(combined);
            appendSnapGuides(guides, aligned, canvas, canvas);
            appendSnapGuides(guides, aligned, candidate.target, canvas, canvasOffset.x() == 0, canvasOffset.y() == 0);
            return combined;
        }
    }
    const auto aligned = bounds.translated(canvasOffset);
    appendSnapGuides(guides, aligned, canvas, canvas);
    for (const auto& target : targets) {
        if (snapAllowed(bounds, aligned, target, targets, allowOverlap)) {
            appendSnapGuides(guides, aligned, target, canvas, canvasOffset.x() == 0, canvasOffset.y() == 0);
        }
    }
    return canvasOffset;
}

qreal resizeFactor(const QPointF& anchor, const QPointF& diagonal, const QPointF& pointer,
                   const QRectF& canvas, bool snap, const QRectF& bounds,
                   const QList<QRectF>& targets, bool allowOverlap, PreviewSnapGuides& guides)
{
    const qreal lengthSquared = QPointF::dotProduct(diagonal, diagonal);
    if (lengthSquared <= 0.0) {
        return 1.0;
    }
    qreal factor = QPointF::dotProduct(diagonal, pointer - anchor) / lengthSquared;
    if (!snap) {
        return factor;
    }
    const QPointF corner = anchor + diagonal * factor;
    const auto offset = snapOffset(QRectF(corner, QSizeF(0, 0)), canvas);
    const qreal dx = !qFuzzyIsNull(diagonal.x()) ? offset.x() / diagonal.x() : 0.0;
    const qreal dy = !qFuzzyIsNull(diagonal.y()) ? offset.y() / diagonal.y() : 0.0;
    const auto scaledBounds = [&](qreal scale) {
        return QRectF(anchor + (bounds.topLeft() - anchor) * scale, bounds.size() * scale);
    };
    const auto before = scaledBounds(factor);
    const auto mark = [&](qreal scale, const QRectF& reference) {
        appendSnapGuides(guides, QRectF(anchor + diagonal * scale, QSizeF(0, 0)), reference, canvas);
    };
    const auto canvasFactor = factor + (dx != 0 && (dy == 0 || std::abs(dx) <= std::abs(dy)) ? dx : dy);
    if (canvasFactor != factor && snapAllowed(before, scaledBounds(canvasFactor), {}, targets, allowOverlap)) {
        mark(canvasFactor, canvas);
        return canvasFactor;
    }
    for (const auto& candidate : moduleSnapOffsets(QRectF(corner, QSizeF(0, 0)), targets)) {
        for (const auto delta : {diagonal.x() == 0 ? 0.0 : candidate.offset.x() / diagonal.x(),
                                 diagonal.y() == 0 ? 0.0 : candidate.offset.y() / diagonal.y()}) {
            const auto next = factor + delta;
            if (delta != 0 && next > 0 && snapAllowed(before, scaledBounds(next), candidate.target,
                                                       targets, allowOverlap)) {
                mark(next, candidate.target);
                return next;
            }
        }
    }
    mark(factor, canvas);
    for (const auto& target : targets) {
        if (snapAllowed(before, before, target, targets, allowOverlap)) mark(factor, target);
    }
    return factor;
}

bool snapsToFullCanvas(const QRectF& bounds, const QRectF& canvas, const QPointF& anchor)
{
    const bool anchoredX = std::abs(anchor.x() - canvas.left()) < 0.5
        || std::abs(anchor.x() - canvas.right()) < 0.5;
    const bool anchoredY = std::abs(anchor.y() - canvas.top()) < 0.5
        || std::abs(anchor.y() - canvas.bottom()) < 0.5;
    return anchoredX && anchoredY
        && std::abs(bounds.left() - canvas.left()) < kSnapDistance
        && std::abs(bounds.top() - canvas.top()) < kSnapDistance
        && std::abs(bounds.right() - canvas.right()) < kSnapDistance
        && std::abs(bounds.bottom() - canvas.bottom()) < kSnapDistance;
}

QRectF relativeRect(const QRectF& bounds, const QRectF& canvas)
{
    const QSizeF size(std::min(1.0, bounds.width() / canvas.width()),
                      std::min(1.0, bounds.height() / canvas.height()));
    const QPointF origin = bounds.topLeft() - canvas.topLeft();
    return {std::clamp(origin.x() / canvas.width(), -8.0, 8.0),
            std::clamp(origin.y() / canvas.height(), -8.0, 8.0),
            size.width(), size.height()};
}

QImage loadSourceImage(const QString& path)
{
    QImage image(path);
    if (image.width() > 1600 || image.height() > 1600) {
        image = image.scaled(1600, 1600, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    if (image.hasAlphaChannel()) {
        const QImage rgba = image.convertToFormat(QImage::Format_ARGB32);
        bool opaque = !rgba.isNull();
        for (int y = 0; opaque && y < rgba.height(); ++y) {
            const auto* row = reinterpret_cast<const QRgb*>(rgba.constScanLine(y));
            opaque = std::all_of(row, row + rgba.width(), [](QRgb pixel) { return qAlpha(pixel) == 255; });
        }
        if (opaque) image = rgba.convertToFormat(QImage::Format_RGB32);
    }
    return image;
}

QStringList encodeDrawing(const std::vector<HydrocapAnnotationStroke>& strokes)
{
    QStringList records;
    for (const auto& stroke : strokes) {
        QJsonArray points;
        for (const auto& point : stroke.points) {
            points.append(QJsonArray{point.x(), point.y()});
        }
        QJsonObject record{{QStringLiteral("tool"), static_cast<int>(stroke.tool)},
                           {QStringLiteral("color"), stroke.color.name(QColor::HexArgb)},
                           {QStringLiteral("width"), stroke.widthRatio},
                           {QStringLiteral("points"), points}};
        if (!stroke.samplingSize.isEmpty()) {
            record.insert(QStringLiteral("samplingSize"),
                          QJsonArray{stroke.samplingSize.width(), stroke.samplingSize.height()});
        }
        if (stroke.samplingScale != 1.0) {
            record.insert(QStringLiteral("samplingScale"), stroke.samplingScale);
        }
        if (!stroke.placement.isIdentity()) {
            const auto& t = stroke.placement;
            record.insert(QStringLiteral("placement"), QJsonArray{t.m11(), t.m12(), t.m21(),
                                                                     t.m22(), t.dx(), t.dy()});
        }
        records.append(QString::fromUtf8(QJsonDocument(record).toJson(QJsonDocument::Compact)));
    }
    return records;
}

std::vector<HydrocapAnnotationStroke> decodeDrawing(const QStringList& records)
{
    std::vector<HydrocapAnnotationStroke> strokes;
    for (const auto& encoded : records) {
        const auto record = QJsonDocument::fromJson(encoded.toUtf8()).object();
        const int tool = record.value(QStringLiteral("tool")).toInt(-1);
        const QColor color(record.value(QStringLiteral("color")).toString());
        const double width = record.value(QStringLiteral("width")).toDouble();
        if (tool < static_cast<int>(HydrocapAnnotationTool::Pen)
            || tool >= static_cast<int>(HydrocapAnnotationTool::Eraser)
            || !color.isValid() || !std::isfinite(width) || width <= 0 || width > 1.0) {
            continue;
        }
        HydrocapAnnotationStroke stroke{static_cast<HydrocapAnnotationTool>(tool), color, width, {}, {}};
        const auto sampling = record.value(QStringLiteral("samplingSize")).toArray();
        if (sampling.size() == 2) {
            stroke.samplingSize = QSize(sampling[0].toInt(), sampling[1].toInt());
        }
        const double samplingScale = record.value(QStringLiteral("samplingScale")).toDouble(1.0);
        if (std::isfinite(samplingScale) && samplingScale > 0.0) {
            stroke.samplingScale = samplingScale;
        }
        const auto placement = record.value(QStringLiteral("placement")).toArray();
        if ((stroke.tool == HydrocapAnnotationTool::Pen || stroke.tool == HydrocapAnnotationTool::Highlighter)
            && placement.size() == 6 && std::all_of(placement.begin(), placement.end(), [](const auto value) {
                return value.isDouble() && std::abs(value.toDouble()) < 4096.0;
            })) {
            const QTransform transform(placement[0].toDouble(), placement[1].toDouble(),
                                       placement[2].toDouble(), placement[3].toDouble(),
                                       placement[4].toDouble(), placement[5].toDouble());
            if (transform.determinant() > 0.0) {
                stroke.placement = transform;
            }
        }
        for (const auto& value : record.value(QStringLiteral("points")).toArray()) {
            const auto pair = value.toArray();
            if (pair.size() == 2 && pair[0].isDouble() && pair[1].isDouble()) {
                stroke.points.append(QPointF(std::clamp(pair[0].toDouble(), -8.0, 8.0),
                                             std::clamp(pair[1].toDouble(), -8.0, 8.0)));
            }
        }
        if (!stroke.points.isEmpty()) {
            strokes.push_back(std::move(stroke));
        }
    }
    return strokes;
}

/**
 * @brief 句柄转十进制字符串，与 `HydrocapVideoTrackConfig::windowId` 同一口径。
 * @param[in] handle 窗口句柄。
 * @return 十进制文本（十进制而不是十六进制：配置里两种都认，十进制写出去更不容易被
 *         手改坏，也省掉 `0x` 前缀的歧义）。
 */
std::string windowHandleToString(const void* handle)
{
    return std::to_string(reinterpret_cast<std::uintptr_t>(handle));
}

/**
 * @brief 取窗口标题（UTF-8），取不到时给一句占位。
 * @param[in] handle 窗口句柄。
 * @return 标题文本。
 */
std::string windowTitleOf(const void* handle)
{
    const HWND window = static_cast<HWND>(const_cast<void*>(handle));
    const int length = GetWindowTextLengthW(window);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(length) + 1U, L'\0');
    const int copied = GetWindowTextW(window, wide.data(), length + 1);
    if (copied <= 0) {
        return {};
    }
    wide.resize(static_cast<std::size_t>(copied));
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.data(), copied, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(bytes), '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0, wide.data(), copied, utf8.data(), bytes, nullptr, nullptr);
    return utf8;
}

/**
 * @brief 状态灯的颜色。
 * @param[in] state 会话状态。
 * @return CSS 颜色，静态存储期。
 * @note 只有颜色在这里：文案必须走 `tr()`，而 `tr()` 的实参是字面量才能被 lupdate
 *       抽出来，所以文案留在 `applyState()` 的 switch 里，不做成表。
 */
const char* stateColor(port::HydrocapSessionState state)
{
    switch (state) {
    case port::HydrocapSessionState::Idle: return "#9e9e9e";
    case port::HydrocapSessionState::Preparing: return "#fb8c00";
    case port::HydrocapSessionState::Recording: return "#e53935";
    case port::HydrocapSessionState::Paused: return "#fb8c00";
    case port::HydrocapSessionState::Finalizing: return "#fb8c00";
    case port::HydrocapSessionState::Completed: return "#43a047";
    case port::HydrocapSessionState::Failed: return "#d32f2f";
    }
    return "#9e9e9e";
}

/**
 * @brief 毫秒转 `hh:mm:ss`。
 * @param[in] milliseconds 已录制毫秒数。
 * @return 定宽文本。
 */
QString formatElapsed(qint64 milliseconds)
{
    if (milliseconds < 0) {
        milliseconds = 0;
    }
    const qint64 total = milliseconds / 1000;
    return QString::asprintf("%02lld:%02lld:%02lld", static_cast<long long>(total / 3600),
                             static_cast<long long>((total / 60) % 60),
                             static_cast<long long>(total % 60));
}

/**
 * @brief 字节转人类可读的 MB / GB。
 * @param[in] bytes 字节数。
 * @return 形如 `12.3 MB`。
 */
QString formatBytes(quint64 bytes)
{
    const double megabytes = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (megabytes >= 1024.0) {
        return QString::asprintf("%.2f GB", megabytes / 1024.0);
    }
    return QString::asprintf("%.1f MB", megabytes);
}

/**
 * @brief 生成一个红色圆点图标（托盘用）。
 * @return 32×32 的图标；系统托盘在没有图标时会退化成一个空白方块。
 */
QIcon makeRecordingIcon(const QColor& color)
{
    QPixmap pixmap(32, 32);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawEllipse(QRectF(4, 4, 24, 24));
    return QIcon(pixmap);
}

/**
 * @brief 倒计时窗口钩子的回调 -> 窗口对象映射。
 * @note `SetWinEventHook` 只给一个函数指针，没有 user-data 参数；每个窗口对象挂一个
 *       钩子，所以用钩子句柄反查。回调可能来自系统的其他线程，读写这张表要加锁。
 */
struct CountdownWindowHookState {
    HydrocapMainWindow* owner{nullptr};
    quintptr window{0};
    std::atomic_bool queued{false}; /**< 是否已经有一个排队中的通知，避免拖动时灌爆事件队列。 */
};

QMutex g_countdownHookMutex;
QHash<HWINEVENTHOOK, QSharedPointer<CountdownWindowHookState>> g_countdownHookOwners;

/**
 * @brief 进程外 WinEvent 回调：目标窗口移动/缩放时让倒计时叠层跟上。
 * @note 只接 `EVENT_OBJECT_LOCATIONCHANGE` 的窗口本身（`OBJID_WINDOW` 或
 *       `OBJID_CLIENT` / `CHILDID_SELF`），子控件的位置变化不关心。回调里不做 Qt 操作，排队回
 *       GUI 线程再改控件；`WINEVENT_OUTOFCONTEXT` 本来就要求调用线程有消息循环。
 */
void CALLBACK onCountdownWindowEvent(HWINEVENTHOOK hook, DWORD event, HWND window,
                                     LONG idObject, LONG idChild, DWORD, DWORD)
{
    if (event != EVENT_OBJECT_LOCATIONCHANGE
        || (idObject != OBJID_WINDOW && idObject != OBJID_CLIENT)
        || idChild != CHILDID_SELF || window == nullptr) {
        return;
    }

    QSharedPointer<CountdownWindowHookState> state;
    {
        QMutexLocker locker(&g_countdownHookMutex);
        state = g_countdownHookOwners.value(hook);
    }
    HydrocapMainWindow* const owner = state != nullptr ? state->owner : nullptr;
    if (state == nullptr || owner == nullptr
        || state->window != reinterpret_cast<quintptr>(window)) {
        return;
    }
    // 快速拖动时同一个窗口一秒能发几十上百条位置事件。这里只保留一条排队中的通知，
    // 后面的直接丢弃；真正的刷新由 GUI 线程上的 16ms 定时器再合并一次。
    if (state->queued.exchange(true)) {
        return;
    }

    const qulonglong windowValue = static_cast<qulonglong>(reinterpret_cast<quintptr>(window));
    QMetaObject::invokeMethod(
        owner,
        [owner, state, windowValue] {
            state->queued.store(false);
            QMetaObject::invokeMethod(
                owner, "onCountdownWindowMoved", Qt::DirectConnection,
                Q_ARG(qulonglong, windowValue));
        },
        Qt::QueuedConnection);
}

} // namespace

class HydrocapMainWindow::ScreenSourceFeed final : public port::IHydrocapVideoFrameSink {
public:
    explicit ScreenSourceFeed(QString configuration) : configuration(std::move(configuration)) {}
    ~ScreenSourceFeed() override
    {
        if (source) {
            (void)source->stop();
        }
    }

    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        if (m_buffer != frame.buffer()) {
            auto image = frameToImage(frame).image;
            const QMutexLocker lock(&m_mutex);
            m_image = std::move(image);
            m_buffer = frame.buffer();
        }
        return {};
    }

    QImage latest()
    {
        const QMutexLocker lock(&m_mutex);
        return m_image;
    }

    const QString configuration;
    std::unique_ptr<port::IHydrocapVideoSource> source;

private:
    QMutex m_mutex;
    QImage m_image;
    std::shared_ptr<const media::HydrocapFrameBuffer> m_buffer;
};

class HydrocapMainWindow::PreviewFrameSink final : public QObject, public port::IHydrocapVideoFrameSink {
public:
    explicit PreviewFrameSink(HydrocapMainWindow& owner) : m_owner(owner) {}

    HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame& frame) override
    {
        const QMutexLocker lock(&m_mutex);
        if (m_latestPts && frame.pts() < *m_latestPts) {
            return {};
        }
        m_latestPts = frame.pts();
        m_latest = frame;
        m_gpuView.reset();
        notifyLocked();
        return {};
    }

    void onPreviewTexture(std::shared_ptr<ID3D11ShaderResourceView> view,
                          media::HydrocapMediaTime pts)
    {
        const QMutexLocker lock(&m_mutex);
        m_latestPts = pts;
        m_latest.reset();
        if (m_gpuView != view) {
            m_gpuView = std::move(view);
            notifyLocked();
        }
    }

    [[nodiscard]] std::shared_ptr<ID3D11ShaderResourceView> latestTexture() const
    {
        const QMutexLocker lock(&m_mutex);
        return m_gpuView;
    }

    bool gpuEnabled{false};

    std::optional<media::HydrocapVideoFrame> latest() const
    {
        const QMutexLocker lock(&m_mutex);
        return m_latest;
    }

private:
    void notifyLocked()
    {
        if (!m_notificationQueued) {
            m_notificationQueued = true;
            // 新帧直接唤醒界面线程。积压时只保留最新帧和一个通知。
            QMetaObject::invokeMethod(this, [this] {
                {
                    const QMutexLocker lock(&m_mutex);
                    m_notificationQueued = false;
                }
                m_owner.presentLatestPreviewFrame(false);
            }, Qt::QueuedConnection);
        }
    }

    HydrocapMainWindow& m_owner;
    mutable QMutex m_mutex;
    std::optional<media::HydrocapVideoFrame> m_latest;
    std::optional<media::HydrocapMediaTime> m_latestPts;
    std::shared_ptr<ID3D11ShaderResourceView> m_gpuView;
    bool m_notificationQueued{false};
};

namespace {
class SourceList final : public QListWidget {
public:
    explicit SourceList(QWidget* parent) : QListWidget(parent)
    {
        setSelectionMode(ExtendedSelection);
        setAcceptDrops(true);
        viewport()->setAcceptDrops(true);
    }

    std::function<void(int, int)> rowMoveRequested;

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        m_pressPosition = event->position().toPoint();
        auto* row = itemAt(event->position().toPoint());
        if (event->button() == Qt::LeftButton && (event->modifiers() & Qt::ShiftModifier) && row) {
            const auto clicked = indexFromItem(row);
            const QModelIndex anchor = m_anchor.isValid() ? QModelIndex(m_anchor) : currentIndex();
            if (anchor.isValid()) {
                m_plainClick = true;
                m_pressedRow = clicked;
                setCurrentItem(row, QItemSelectionModel::NoUpdate);
                const auto mode = (event->modifiers() & Qt::ControlModifier)
                    ? QItemSelectionModel::Select : QItemSelectionModel::ClearAndSelect;
                selectionModel()->select(anchor.row() <= clicked.row()
                                             ? QItemSelection(anchor, clicked)
                                             : QItemSelection(clicked, anchor), mode);
                event->accept();
                return;
            }
        }
        m_plainClick = event->button() == Qt::LeftButton
            && !(event->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier));
        if (event->button() == Qt::LeftButton) {
            m_anchor = row ? QPersistentModelIndex(indexFromItem(row)) : QPersistentModelIndex();
        }
        if (!m_plainClick) {
            QListWidget::mousePressEvent(event);
            return;
        }
        m_pressedRow = row ? QPersistentModelIndex(indexFromItem(row)) : QPersistentModelIndex();
        setFocus(Qt::MouseFocusReason);
        if (!row || (row->isSelected() && selectedItems().size() == 1)) {
            setCurrentItem(nullptr, QItemSelectionModel::Clear);
            clearSelection();
        } else {
            setCurrentItem(row, QItemSelectionModel::ClearAndSelect);
        }
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (!m_plainClick || event->button() != Qt::LeftButton) {
            QListWidget::mouseReleaseEvent(event);
            return;
        }
        m_plainClick = false;
        const auto* row = itemAt(event->position().toPoint());
        if (row && indexFromItem(row) == m_pressedRow) {
            emit itemClicked(itemFromIndex(m_pressedRow));
        }
        m_pressedRow = QPersistentModelIndex();
        event->accept();
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (!m_plainClick || event->buttons() != Qt::LeftButton || !m_pressedRow.isValid()) {
            QListWidget::mouseMoveEvent(event);
            return;
        }
        if ((event->position().toPoint() - m_pressPosition).manhattanLength()
            < QApplication::startDragDistance()) {
            return;
        }
        const QModelIndex index(m_pressedRow);
        if (!index.isValid()) {
            return;
        }
        m_dragging = true;
        m_plainClick = false;
        QDrag drag(this);
        auto* mime = new QMimeData;
        mime->setData(QStringLiteral("application/x-hydrocap-source-row"),
                      QByteArray::number(index.row()));
        drag.setMimeData(mime);
        drag.exec(Qt::MoveAction);
        m_dragging = false;
        m_pressedRow = QPersistentModelIndex();
    }

    void dragEnterEvent(QDragEnterEvent* event) override
    {
        if (event->mimeData()->hasFormat(QStringLiteral("application/x-hydrocap-source-row"))) {
            m_dropRow = insertionRow(event->position().toPoint());
            viewport()->update();
            event->acceptProposedAction();
            return;
        }
        event->ignore();
    }

    void dragMoveEvent(QDragMoveEvent* event) override
    {
        if (event->mimeData()->hasFormat(QStringLiteral("application/x-hydrocap-source-row"))) {
            m_dropRow = insertionRow(event->position().toPoint());
            viewport()->update();
            event->acceptProposedAction();
            return;
        }
        event->ignore();
    }

    void dragLeaveEvent(QDragLeaveEvent* event) override
    {
        m_dropRow = -1;
        viewport()->update();
        QListWidget::dragLeaveEvent(event);
    }

    void dropEvent(QDropEvent* event) override
    {
        if (!event->mimeData()->hasFormat(QStringLiteral("application/x-hydrocap-source-row"))) {
            event->ignore();
            return;
        }
        bool ok = false;
        const int from = event->mimeData()->data(QStringLiteral("application/x-hydrocap-source-row")).toInt(&ok);
        const int target = insertionRow(event->position().toPoint());
        m_dropRow = -1;
        viewport()->update();
        event->acceptProposedAction();
        if (ok && from != target && from + 1 != target && rowMoveRequested) {
            rowMoveRequested(from, target);
        }
    }

    void paintEvent(QPaintEvent* event) override
    {
        QListWidget::paintEvent(event);
        if (m_dropRow < 0) {
            return;
        }
        QPainter painter(viewport());
        painter.setPen(QPen(palette().highlight().color(), 2));
        const int y = m_dropRow >= count()
            ? viewport()->height() - 1
            : visualItemRect(item(m_dropRow)).top();
        painter.drawLine(4, y, viewport()->width() - 4, y);
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton
            && !(event->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier))) {
            if (auto* row = itemAt(event->position().toPoint())) {
                m_plainClick = true;
                m_pressedRow = QPersistentModelIndex();
                setCurrentItem(row, QItemSelectionModel::ClearAndSelect);
                emit itemDoubleClicked(row);
                event->accept();
                return;
            }
        }
        QListWidget::mouseDoubleClickEvent(event);
    }

private:
    int insertionRow(const QPoint& position) const
    {
        for (int row = 0; row < count(); ++row) {
            if (position.y() < visualItemRect(item(row)).center().y()) {
                return row;
            }
        }
        return count();
    }

    bool m_plainClick{false};
    bool m_dragging{false};
    QPoint m_pressPosition;
    int m_dropRow{-1};
    QPersistentModelIndex m_pressedRow;
    QPersistentModelIndex m_anchor;
};
} // namespace

namespace {

std::shared_ptr<const hydrocap::preview::Image> toPreviewImage(const QImage& source)
{
    if (source.isNull()) {
        return {};
    }
    const QImage rgba = source.format() == QImage::Format_RGBA8888_Premultiplied
        ? source : source.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    if (rgba.isNull()) {
        return {};
    }
    auto image = std::make_shared<hydrocap::preview::Image>();
    image->width = rgba.width();
    image->height = rgba.height();
    const auto rowBytes = static_cast<std::size_t>(image->width) * 4U;
    image->pixels.resize(rowBytes * static_cast<std::size_t>(image->height));
    for (int y = 0; y < image->height; ++y) {
        std::memcpy(image->pixels.data() + rowBytes * static_cast<std::size_t>(y),
                    rgba.constScanLine(y), rowBytes);
    }
    return image;
}

QImage fromPreviewImage(const hydrocap::preview::Image& source)
{
    if (!source.valid()) {
        return {};
    }
    QImage image(source.width, source.height, QImage::Format_RGBA8888_Premultiplied);
    if (image.isNull()) {
        return {};
    }
    const auto rowBytes = static_cast<std::size_t>(source.width) * 4U;
    for (int y = 0; y < source.height; ++y) {
        std::memcpy(image.scanLine(y), source.pixels.data() + rowBytes * static_cast<std::size_t>(y),
                    rowBytes);
    }
    return image;
}

// 不复制像素：渲染结果或抓帧转成不可变共享 Image 后，显示层只借用它的内存。
// QImage 的 cleanup 回调持有 shared_ptr，保证预览缓存替换后正在绘制的视图仍然有效。
QImage viewPreviewImage(std::shared_ptr<const hydrocap::preview::Image> source)
{
    if (!source || !source->valid()) {
        return {};
    }
    auto* holder = new std::shared_ptr<const hydrocap::preview::Image>(std::move(source));
    const auto* data = holder->get();
    const int imageWidth = data->width;
    const int imageHeight = data->height;
    const qsizetype bytesPerLine = static_cast<qsizetype>(imageWidth) * 4;
    const auto cleanup = [](void* info) {
        delete static_cast<std::shared_ptr<const hydrocap::preview::Image>*>(info);
    };
    QImage image(const_cast<std::uint8_t*>(data->pixels.data()), imageWidth, imageHeight,
                 bytesPerLine, QImage::Format_RGBA8888_Premultiplied, cleanup, holder);
    if (image.isNull()) {
        delete holder;
    }
    return image;
}

QImage rasterizePreviewText(const HydrocapSourceLayerVisual& layer, const QSize& pixelSize)
{
    QImage image(pixelSize, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) {
        return {};
    }
    image.fill(Qt::transparent);
    QPainter painter(&image);
    paintSourceLayer(painter, QRectF(QPointF(0.0, 0.0), QSizeF(pixelSize)), layer);
    return image;
}

} // namespace

class HydrocapMainWindow::PreviewCanvas final : public QLabel {
public:
    explicit PreviewCanvas(QWidget* parent = nullptr) : QLabel(parent)
    {
        setAttribute(Qt::WA_OpaquePaintEvent);
        if (QGuiApplication::platformName() == QStringLiteral("windows")) {
            setAttribute(Qt::WA_NativeWindow);
        }
    }

    void setScreenVisible(bool visible)
    {
        m_screenVisible = visible;
        invalidateComposition();
        update();
    }

    void setPreviewBackend(HydrocapPreviewBackend backend)
    {
        m_previewBackendPreference = backend;
        m_d3d11PreviewUnavailable = false;
        m_d3d11PreviewError.clear();
        m_d3d11PreviewBackend = std::make_unique<hydrocap::preview::D3D11RenderBackend>();
        m_cachedPreviewImage.reset();
        invalidateComposition();
        update();
    }

    void setScreenPlacement(const QRectF& placement)
    {
        if (m_screenPlacement == placement)
            return;
        m_screenPlacement = placement;
        invalidateComposition();
        update();
    }

    [[nodiscard]] bool canPresentNativeFrame() const
    {
        return m_previewBackendPreference == HydrocapPreviewBackend::Gpu
            && !m_d3d11PreviewUnavailable
            && !property("_hydrocapForceLegacyPreview").toBool()
            && QGuiApplication::platformName() == QStringLiteral("windows")
            && !qEnvironmentVariableIsSet("HYDROCAP_GUI_TEST_DISABLE_DIRECT_PRESENT");
    }

    [[nodiscard]] ID3D11Device* deviceForCapture()
    {
        return canPresentNativeFrame() ? m_d3d11PreviewBackend->deviceForCapture() : nullptr;
    }

    void discardGpuFrame()
    {
        if (m_gpuView) {
            m_gpuView.reset();
            m_previewRings.clear();
            invalidateComposition();
            update();
        }
    }

    void setPreviewClicks(capture::HydrocapGrabRegion region, HWND window,
                          const capture::HydrocapClickHotspot& hotspot)
    {
        m_clickDurationMs = region.clickHighlight.enabled ? region.clickHighlight.durationMs : 0;
        for (const auto& style : region.extraClickHighlights) {
            if (style.enabled) {
                m_clickDurationMs = std::max(m_clickDurationMs, style.durationMs);
            }
        }
        m_clickRegion = std::move(region);
        m_clickRegion->clickHotspot = &hotspot;
        m_clickWindow = window;
    }

    void clearPreviewClicks()
    {
        m_clickRegion.reset();
        m_clickWindow = nullptr;
        if (!m_previewRings.empty()) {
            m_previewRings.clear();
            update();
        }
    }

    void advancePreviewClicks()
    {
        if (!m_clickRegion || !m_gpuView) {
            return;
        }
        const bool hadRings = !m_previewRings.empty();
        m_previewRings.clear();
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const auto marks = m_clickRegion->clickHotspot->snapshotSince(now - m_clickDurationMs);
        if (!marks.empty()) {
            POINT origin{m_clickRegion->x, m_clickRegion->y};
            if (m_clickWindow) {
                POINT client{};
                if (ClientToScreen(m_clickWindow, &client)) {
                    origin = client;
                }
            }
            using RingRenderer = capture::HydrocapClickHighlightRenderer;
            const QRect captureBounds(QPoint(), m_sourceSize);
            const auto addStyle = [&](const capture::HydrocapClickHighlightStyle& style) {
                if (!style.enabled || !style.valid()) {
                    return;
                }
                for (const auto& mark : marks) {
                    if ((style.buttonMask & mark.button) == 0) {
                        continue;
                    }
                    const auto age = now - mark.timeMs;
                    const auto radius = RingRenderer::radiusAt(age, style.durationMs, style.radiusPx);
                    if (radius <= 0) {
                        continue;
                    }
                    const QPoint center(mark.x - origin.x + style.offsetX, mark.y - origin.y + style.offsetY);
                    const auto color = style.colorFor(mark.button);
                    const int extent = static_cast<int>(std::ceil(radius + RingRenderer::edgePadding));
                    const QRect bounds = QRect(center - QPoint(extent, extent),
                                               QSize(2 * extent + 1, 2 * extent + 1))
                                             .intersected(captureBounds);
                    if (bounds.isEmpty()) {
                        continue;
                    }
                    const hydrocap::preview::D3D11ClickRing ring{
                        {static_cast<float>(bounds.x() - center.x()) - 0.5f,
                         static_cast<float>(bounds.y() - center.y()) - 0.5f},
                        {static_cast<float>(bounds.width()), static_cast<float>(bounds.height())},
                        static_cast<float>(radius),
                        static_cast<float>(RingRenderer::thicknessAt(radius, style.ringWidthPx)),
                        {std::uint8_t((color >> 16) & 255), std::uint8_t((color >> 8) & 255),
                         std::uint8_t(color & 255), 255},
                        {style.shadowRed, style.shadowGreen, style.shadowBlue, 255},
                    };
                    m_previewRings.push_back({bounds, ring,
                        static_cast<float>(RingRenderer::alphaAt(age, style.durationMs))});
                }
            };
            addStyle(m_clickRegion->clickHighlight);
            for (const auto& style : m_clickRegion->extraClickHighlights) {
                addStyle(style);
            }
        }
        if (hadRings || !m_previewRings.empty()) {
            update();
        }
    }

    bool setGpuFrame(std::shared_ptr<ID3D11ShaderResourceView> view)
    {
        if (m_gpuView == view) {
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        if (!resource || FAILED(resource.As(&texture))) {
            return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        m_gpuView = std::move(view);
        m_videoPixels.reset();
        m_nativeFrameImage = {};
        m_immutableFrame.reset();
        publishFrame({}, QSize(static_cast<int>(desc.Width), static_cast<int>(desc.Height)), false);
        return true;
    }

    bool setNativeFrame(const media::HydrocapVideoFrame& frame, bool alreadyComposited)
    {
        const auto& format = frame.format();
        if (!canPresentNativeFrame() || !frame.valid()
            || format.pixelFormat != media::HydrocapPixelFormat::Bgra) {
            return false;
        }
        const auto& plane = frame.planes().front();
        const auto& buffer = frame.buffer();
        const auto rowBytes = static_cast<std::size_t>(format.width) * 4U;
        const auto address = reinterpret_cast<std::uintptr_t>(plane.data);
        const auto base = reinterpret_cast<std::uintptr_t>(buffer->data());
        if (address < base || address - base >= buffer->size() || address % 4U != 0
            || plane.stride < 0 || plane.stride % 4 != 0 || static_cast<std::size_t>(plane.stride) < rowBytes
            || static_cast<std::size_t>(plane.stride) > std::numeric_limits<unsigned>::max()) {
            return false;
        }
        const auto available = buffer->size() - (address - base);
        if (rowBytes > available || static_cast<std::size_t>(format.height - 1)
            > (available - rowBytes) / static_cast<std::size_t>(plane.stride)) {
            return false;
        }
        auto pixels = std::shared_ptr<const std::uint8_t>(buffer, plane.data);
        auto* owner = new std::shared_ptr<const std::uint8_t>(pixels);
        const QImage view(plane.data, format.width, format.height, plane.stride,
                          QImage::Format_ARGB32, [](void* pointer) {
                              delete static_cast<std::shared_ptr<const std::uint8_t>*>(pointer);
                          }, owner);
        if (view.isNull()) {
            delete owner;
            return false;
        }
        m_gpuView.reset();
        m_previewRings.clear();
        m_videoPixels = std::move(pixels);
        m_videoStride = static_cast<unsigned>(plane.stride);
        m_immutableFrame.reset();
        m_nativeFrameImage = view;
        publishFrame(view, view.size(), alreadyComposited);
        return true;
    }

    void setFrame(const QImage& image, const QSize& sourceSize, bool alreadyComposited)
    {
        m_gpuView.reset();
        m_previewRings.clear();
        m_videoPixels.reset();
        m_nativeFrameImage = {};
        m_immutableFrame = toPreviewImage(image);
        publishFrame(image, sourceSize, alreadyComposited);
    }

    void publishFrame(const QImage& image, const QSize& sourceSize, bool alreadyComposited)
    {
        const bool overlayChanged = m_sourceSize != sourceSize
            || m_alreadyComposited != alreadyComposited || !m_status.isEmpty();
        m_sourceSize = sourceSize;
        m_alreadyComposited = alreadyComposited;
        m_status.clear();
        m_frameImageDpr = image.devicePixelRatio();
        setProperty("previewFrameImage", image);
        setProperty("previewFrameStorage", m_gpuView ? QStringLiteral("wgc-texture")
                    : m_videoPixels ? QStringLiteral("bgra") : QStringLiteral("image"));
        setProperty("previewFrameSerial",
                    property("previewFrameSerial").toULongLong() + 1);
        if (!pixmap().isNull() || !text().isEmpty()) {
            QLabel::setPixmap(QPixmap());
        }
        invalidateComposition(overlayChanged);
        update();
    }

    void showFrameStatus(const QString& status)
    {
        if (frameRect().isEmpty()) {
            setText(status);
        } else if (m_status != status) {
            m_status = status;
            m_overlayImage.reset();
            update();
        }
    }

    void setLayers(QList<HydrocapSourceLayerVisual> layers, QList<qsizetype> layerIds,
                   QList<qsizetype> zOrder, qsizetype selected, SourceKind source,
                   bool locked, QList<std::pair<SourceKind, qsizetype>> group)
    {
        m_layers = std::move(layers);
        m_layerIds = std::move(layerIds);
        m_textImages.removeIf([this](auto it) {
            const auto visual = visualIndex(it.key());
            return visual < 0 || m_layers[visual].text.isEmpty();
        });
        for (auto it = m_liveScreens.cbegin(); it != m_liveScreens.cend(); ++it) {
            const auto index = visualIndex(it.key());
            if (index >= 0) {
                m_layers[index].image = it.value();
            }
        }
        m_zOrder = std::move(zOrder);
        m_selected = selected;
        m_selectedSource = source;
        m_selectedLocked = locked;
        m_groupSelection = std::move(group);
        invalidateComposition();
        update();
    }

    struct CameraFrame {
        QImage image;
        HydrocapCameraOptions options;
    };

    void setScreenFrames(QHash<qsizetype, QImage> frames)
    {
        bool changed = false;
        bool sizeChanged = false;
        for (auto id : m_layerIds) {
            const auto next = frames.value(id);
            const auto old = m_liveScreens.value(id);
            if (old.cacheKey() == next.cacheKey()) {
                continue;
            }
            m_layers[visualIndex(id)].image = next;
            changed = true;
            sizeChanged |= old.size() != next.size();
        }
        m_liveScreens = std::move(frames);
        if (changed) {
            invalidateComposition(sizeChanged);
            update();
        }
    }

    void setCameraFrames(QHash<qsizetype, CameraFrame> frames)
    {
        bool changed = frames.size() != m_cameraFrames.size();
        bool geometryChanged = changed;
        for (auto it = frames.cbegin(); it != frames.cend(); ++it) {
            const auto previous = m_cameraFrames.constFind(it.key());
            if (previous == m_cameraFrames.cend()) {
                changed = geometryChanged = true;
                continue;
            }
            geometryChanged |= previous->image.size() != it->image.size()
                || previous->image.hasAlphaChannel() != it->image.hasAlphaChannel()
                || previous->options != it->options;
            changed |= previous->image.cacheKey() != it->image.cacheKey();
        }
        if (changed || geometryChanged) {
            m_cameraFrames = std::move(frames);
            invalidateComposition(geometryChanged);
            update();
        }
    }

    void setCameraLayerOptions(qsizetype index, const HydrocapCameraOptions& options)
    {
        auto camera = m_cameraFrames.find(index);
        if (camera != m_cameraFrames.end() && camera->options != options) {
            camera->options = options;
            invalidateComposition();
            update();
        }
    }

    static QRect cameraPlacement(const QRect& frame, const CameraFrame& camera)
    {
        if (camera.image.isNull() || frame.isEmpty()) {
            return {};
        }
        const auto box = computeCameraRect(frame.width(), frame.height(), camera.image.width(),
                                           camera.image.height(), camera.options);
        return {frame.x() + box.x, frame.y() + box.y, box.width, box.height};
    }

    static void paintCameraImage(QPainter& painter, const QRect& rect, const QImage& image,
                                 const HydrocapCameraOptions& options)
    {
        if (options.mirror) {
            painter.save();
            painter.translate(qreal(rect.x()) * 2 + rect.width(), 0);
            painter.scale(-1, 1);
        }
        painter.drawImage(rect, image, cameraCropRect(image.size(), options.crop));
        if (options.mirror) {
            painter.restore();
        }
    }

    void setCameraFrame(const QImage& image, const HydrocapCameraOptions& options)
    {
        const bool changed = image.cacheKey() != m_cameraImage.cacheKey();
        const bool geometryChanged = image.size() != m_cameraImage.size()
            || image.hasAlphaChannel() != m_cameraImage.hasAlphaChannel();
        m_cameraImage = image;
        const bool optionsChanged = m_cameraOptions != options;
        m_cameraOptions = options;
        if (changed || optionsChanged) {
            invalidateComposition(optionsChanged || geometryChanged);
            update();
        }
    }

    void setCameraPlacement(const HydrocapCameraOptions& options)
    {
        if (m_cameraOptions == options)
            return;
        m_cameraOptions = options;
        invalidateComposition();
        update();
    }

    void setDrawing(HydrocapAnnotationOverlay* drawing)
    {
        m_drawing = drawing;
        m_drawingImage = {};
        m_drawingOverflowImage = {};
        m_drawingOverflowPreview.reset();
        m_drawingBounds = {};
        invalidateComposition();
        update();
    }

    void invalidateComposition(bool overlayChanged = true)
    {
        ++m_compositionRevision;
        m_compositionCacheValid = false;
        if (overlayChanged) {
            m_visibleTokens.clear();
            m_overlayImage.reset();
        }
    }

    void setSnapGuides(PreviewSnapGuides guides)
    {
        if (m_snapGuides == guides) return;
        m_snapGuides = std::move(guides);
        m_overlayImage.reset();
        update();
    }

    const QList<bool>& visibleTokens(const QRect& frame, const std::vector<QRect>& rects) const
    {
        if (m_visibleTokens.size() == m_zOrder.size() && m_visibilityFrame == frame) return m_visibleTokens;
        QList<HydrocapLayerFootprint> footprints;
        for (const auto token : m_zOrder) {
            if (token == -3) {
                const auto box = QTransform::fromScale(frame.width(), frame.height()).mapRect(m_screenPlacement)
                    .translated(frame.topLeft());
                HydrocapSourceLayerVisual screen;
                screen.visible = m_screenVisible;
                screen.sharedCapture = true;
                footprints.append(sourceLayerFootprint(screen, box, frame.size()));
            } else if (token == -1 || m_cameraFrames.contains(token)) {
                const CameraFrame camera = token == -1 ? CameraFrame{m_cameraImage, m_cameraOptions}
                    : m_cameraFrames.value(token);
                const QRect box = cameraPlacement(frame, camera);
                footprints.append({box, !camera.image.hasAlphaChannel() ? QRegion(box) : QRegion()});
            } else if (const auto visual = visualIndex(token); visual >= 0) {
                auto footprint = sourceLayerFootprint(m_layers[visual], rects[visual].translated(frame.topLeft()),
                    m_layers[visual].sharedCapture ? (m_sourceSize.isEmpty() ? frame.size() : m_sourceSize) : QSize());
                if (m_liveScreens.contains(token)) footprint.opaque = QRegion();
                footprints.append(footprint);
            } else {
                footprints.append({{}, {}, false});
            }
        }
        m_visibilityFrame = frame;
        m_visibleTokens = visibleCompositionLayers(frame, footprints);
        return m_visibleTokens;
    }

    QList<QRectF> snapTargets(const QList<qsizetype>& excluded) const
    {
        QList<QRectF> targets;
        for (const auto token : m_zOrder) {
            if (excluded.contains(token)) continue;
            QRectF bounds;
            if (token == -3) bounds = screenRect();
            else if (token == -1) bounds = cameraRect();
            else if (token == -2) bounds = drawingRect();
            else if (const auto index = visualIndex(token); index >= 0 && m_layers[index].visible) {
                const auto& visual = m_layers[index];
                auto box = QRectF(layerRect(token));
                if (box.isEmpty() && visual.canvasPlacement) {
                    const auto& base = *visual.canvasPlacement;
                    const QRect frame = frameRect();
                    const QRectF normalized(visual.position.value_or(base.topLeft()), base.size() * visual.scale);
                    box = QTransform::fromScale(frame.width(), frame.height()).mapRect(normalized)
                        .translated(frame.topLeft());
                }
                bounds = sourceLayerTransform(box, visual.rotation).mapRect(box);
            } else if (token >= 0 && m_cameraFrames.contains(token)) {
                bounds = layerRect(token);
            }
            if (!bounds.isEmpty()) targets.append(bounds);
        }
        return targets;
    }

    void resizeEvent(QResizeEvent* event) override
    {
        QLabel::resizeEvent(event);
        invalidateComposition();
    }

    // 把当前配置里的全部图层（屏幕基项、图片/文字、摄像头、绘图）合成到一张原始画面上，
    // 供“使用当前配置截图”使用。坐标全部按画面比例换算，因此与预览看到的构图一致，
    // 但输出保持抓帧的原始分辨率。预览的交互框/状态文字不会画进去。
    [[nodiscard]] QImage composedImage(const QImage& base) const
    {
        if (base.isNull()) {
            return {};
        }
        const QSize size = base.size();
        QImage canvas(size, QImage::Format_ARGB32_Premultiplied);
        canvas.fill(Qt::black);
        QPainter painter(&canvas);
        const QRect frame(QPoint(), size);
        const QPixmap current = QPixmap::fromImage(base);
        const auto rects = sourceLayerRects(size, m_layers);
        const auto drawLayer = [&](qsizetype visual) {
            if (visual < 0 || visual >= m_layers.size() || !m_layers[visual].visible) {
                return;
            }
            const QRect rect = rects[static_cast<std::size_t>(visual)];
            if (rect.isEmpty()) {
                return;
            }
            if (m_layers[visual].sharedCapture) {
                painter.save();
                painter.setWorldTransform(sourceLayerTransform(rect, m_layers[visual].rotation), true);
                paintSourceImage(painter, rect, current.toImage(), m_layers[visual].appearance);
                painter.restore();
                return;
            }
            painter.save();
            painter.setRenderHint(QPainter::SmoothPixmapTransform);
            painter.setWorldTransform(
                sourceLayerTransform(QRectF(rect), m_layers[visual].rotation), true);
            paintSourceLayer(painter, QRectF(rect), m_layers[visual]);
            painter.restore();
        };
        const auto paintCamera = [&] {
            if (m_cameraImage.isNull()) {
                return;
            }
            const auto box = computeCameraRect(size.width(), size.height(),
                                               m_cameraImage.width(), m_cameraImage.height(),
                                               m_cameraOptions);
            const QRect camera(box.x, box.y, box.width, box.height);
            if (!camera.isEmpty()) {
                paintCameraImage(painter, camera, m_cameraImage, m_cameraOptions);
            }
        };
        const auto paintDrawing = [&] {
            // composedImage 是离屏合成：无论预览上的绘图控件是否可见，都要把笔画画进来。
            if (!m_drawing) {
                return;
            }
            const auto strokes = m_drawing->snapshot();
            if (!strokes.empty()) {
                paintAnnotationStrokes(painter, size, strokes);
            }
        };
        const auto paintScreen = [&] {
            if (!m_screenVisible) {
                return;
            }
            const QRectF screen(frame.left() + m_screenPlacement.x() * frame.width(),
                                frame.top() + m_screenPlacement.y() * frame.height(),
                                m_screenPlacement.width() * frame.width(),
                                m_screenPlacement.height() * frame.height());
            if (!screen.isEmpty()) {
                painter.drawPixmap(screen, current, QRectF(current.rect()));
            }
        };
        if (!m_zOrder.isEmpty()) {
            const QList<bool> visible = visibleTokens(frame, rects);
            for (qsizetype i = 0; i < m_zOrder.size(); ++i) {
                if (!visible[i]) continue;
                const auto token = m_zOrder[i];
                if (token >= 0) {
                    const auto camera = m_cameraFrames.constFind(token);
                    if (camera != m_cameraFrames.cend()) {
                        paintCameraImage(painter, cameraPlacement(frame, camera.value()),
                                         camera->image, camera->options);
                    } else {
                        drawLayer(visualIndex(token));
                    }
                } else if (token == -1) {
                    paintCamera();
                } else if (token == -2) {
                    paintDrawing();
                } else if (token == -3) {
                    paintScreen();
                }
            }
        } else {
            paintScreen();
            for (qsizetype i = 0; i < m_layers.size(); ++i) {
                if (m_layers[i].sharedCapture) {
                    drawLayer(i);
                }
            }
            paintCamera();
            paintSourceLayers(painter, frame, m_layers, false);
            paintDrawing();
        }
        return canvas;
    }

    QImage currentFrameImage() const
    {
        if (!pixmap().isNull()) {
            const QPixmap current = pixmap();
            if (current.cacheKey() != m_externalFrameKey) {
                m_externalFrameKey = current.cacheKey();
                m_externalFrameImage = current.toImage();
            }
            return m_externalFrameImage;
        }
        return m_videoPixels ? m_nativeFrameImage : viewPreviewImage(m_immutableFrame);
    }

    [[nodiscard]] std::shared_ptr<const hydrocap::preview::Image> framePreviewImage()
    {
        if (!pixmap().isNull()) {
            const QPixmap current = pixmap();
            if (!m_externalPreviewImage || current.cacheKey() != m_externalPreviewKey) {
                m_externalPreviewImage = toPreviewImage(current.toImage());
                m_externalPreviewKey = current.cacheKey();
                // QLabel::setPixmap 不是虚函数，外部直接换图时不会经过
                // setFrame；这里以 pixmap cacheKey 作为不可变帧身份补上失效。
                invalidateComposition();
            }
            return m_externalPreviewImage;
        }
        if (!m_immutableFrame && m_videoPixels) {
            m_immutableFrame = toPreviewImage(m_nativeFrameImage);
        }
        return m_immutableFrame;
    }

    QRect frameRect() const
    {
        const QImage current = m_gpuView ? QImage{} : currentFrameImage();
        if ((!m_gpuView && current.isNull()) || contentsRect().isEmpty()) {
            return {};
        }
        const QSize fitted = m_sourceSize.isEmpty()
            ? QSize(qRound(current.width() / m_frameImageDpr),
                    qRound(current.height() / m_frameImageDpr))
            : m_sourceSize.scaled(contentsRect().size(), Qt::KeepAspectRatio);
        QRect rect(QPoint(), fitted);
        rect.moveCenter(contentsRect().center());
        return rect;
    }

    bool hasEditableFrame() const { return !m_alreadyComposited && !frameRect().isEmpty(); }

    QRectF screenRect() const
    {
        if (!m_screenVisible || !hasEditableFrame()) {
            return {};
        }
        const QRectF frame(frameRect());
        return {frame.left() + m_screenPlacement.x() * frame.width(),
                frame.top() + m_screenPlacement.y() * frame.height(),
                m_screenPlacement.width() * frame.width(),
                m_screenPlacement.height() * frame.height()};
    }

    QRectF drawingRect() const
    {
        return !m_drawing || m_drawing->isVisible() || m_drawingBounds.isEmpty() ? QRectF()
            : QRectF(m_drawingBounds.translated(frameRect().topLeft()));
    }

    QRect cameraRect() const
    {
        if (!hasEditableFrame() || m_cameraImage.isNull()) {
            return {};
        }
        const auto frame = frameRect();
        const auto box = computeCameraRect(frame.width(), frame.height(), m_cameraImage.width(),
                                           m_cameraImage.height(), m_cameraOptions);
        return QRect(frame.x() + box.x, frame.y() + box.y, box.width, box.height);
    }

    bool drawingAt(const QPoint& point) const
    {
        const auto frame = frameRect();
        if (!m_drawing || m_drawing->isVisible() || m_alreadyComposited
            || m_drawingImage.isNull()) {
            return false;
        }
        if (!frame.contains(point)) {
            return drawingRect().contains(point);
        }
        const qreal pixelRatio = m_drawingImage.devicePixelRatio();
        const QPointF local = point - frame.topLeft();
        const QRect nearby = QRectF((local - QPointF(5, 5)) * pixelRatio,
                                    QSizeF(11, 11) * pixelRatio)
                                 .toAlignedRect().intersected(m_drawingImage.rect());
        for (int y = nearby.top(); y <= nearby.bottom(); ++y) {
            const auto* row = reinterpret_cast<const QRgb*>(m_drawingImage.constScanLine(y));
            for (int x = nearby.left(); x <= nearby.right(); ++x) {
                if (qAlpha(row[x]) > 0) {
                    return true;
                }
            }
        }
        return false;
    }

    QRect layerRect(qsizetype index) const
    {
        const QRect frame = frameRect();
        if (frame.isEmpty() || m_alreadyComposited) {
            return {};
        }
        const auto camera = m_cameraFrames.constFind(index);
        if (camera != m_cameraFrames.cend() && m_zOrder.contains(index)) {
            return cameraPlacement(frame, camera.value());
        }
        const qsizetype visual = visualIndex(index);
        if (visual < 0 || !m_layers[visual].visible) {
            return {};
        }
        const auto rects = sourceLayerRects(frame.size(), m_layers);
        return rects[static_cast<std::size_t>(visual)].translated(frame.topLeft());
    }

    QTransform layerTransform(qsizetype index) const
    {
        const qsizetype visual = visualIndex(index);
        return sourceLayerTransform(QRectF(layerRect(index)),
                                    visual >= 0 ? m_layers[visual].rotation : 0.0);
    }

    qsizetype selectedLayer() const { return m_selected; }

    QPolygonF layerCorners(qsizetype index) const
    {
        const QRectF rect(layerRect(index));
        return layerTransform(index).map(
            QPolygonF{rect.topLeft(), rect.topRight(), rect.bottomRight(), rect.bottomLeft()});
    }

    QPointF rotationHandle(qsizetype index) const
    {
        const QRectF rect(layerRect(index));
        return layerTransform(index).map(QPointF(rect.center().x(), rect.top() - 19.0));
    }

    bool canRotate(qsizetype index) const
    {
        const qsizetype visual = visualIndex(index);
        return visual >= 0 && !m_layers[visual].sharedCapture;
    }

    QRectF sourceBounds(SourceKind kind, qsizetype index) const
    {
        if (index >= 0) {
            return layerRect(index);
        }
        switch (kind) {
        case SourceKind::Screen: return screenRect();
        case SourceKind::Camera: return cameraRect();
        case SourceKind::Drawing: return drawingRect();
        default: return {};
        }
    }

    QRectF groupBounds() const
    {
        const bool drawingSelected = m_groupSelection.size() == 1
            && m_groupSelection.front().first == SourceKind::Drawing;
        if ((m_groupSelection.size() < 2 && !drawingSelected) || !hasEditableFrame()) {
            return {};
        }
        QRectF bounds;
        for (const auto& [kind, index] : m_groupSelection) {
            const QRectF box = sourceBounds(kind, index);
            if (!box.isEmpty()) {
                bounds = bounds.united(index >= 0 ? layerTransform(index).mapRect(box) : box);
            }
        }
        return bounds;
    }

    bool groupCanRotate() const
    {
        return std::all_of(m_groupSelection.begin(), m_groupSelection.end(), [this](const auto& source) {
            return source.first == SourceKind::Drawing || canRotate(source.second);
        });
    }

    int groupHandleAt(const QPointF& point) const
    {
        const QRectF bounds = groupBounds();
        if (bounds.isEmpty()) {
            return -1;
        }
        if (groupCanRotate() && QLineF(point, groupRotationHandle(bounds)).length() <= 8) {
            return -2;
        }
        const std::array corners{bounds.topLeft(), bounds.topRight(),
                                 bounds.bottomRight(), bounds.bottomLeft()};
        for (int i = 0; i < 4; ++i) {
            if (QLineF(point, corners[i]).length() <= 8) {
                return i;
            }
        }
        return -1;
    }

    static QPointF groupRotationHandle(const QRectF& bounds)
    {
        return {bounds.center().x(), bounds.top() - 19.0};
    }

    qsizetype layerAt(const QPoint& point, bool includeSharedCaptures = true) const
    {
        const QRect frame = frameRect();
        if (m_alreadyComposited || frame.isEmpty()) {
            return -1;
        }
        const auto rects = sourceLayerRects(frame.size(), m_layers);
        qsizetype screen = -1;
        if (!m_zOrder.isEmpty()) {
            for (qsizetype token = m_zOrder.size(); token > 0; --token) {
                const qsizetype id = m_zOrder[token - 1];
                if (id < 0) {
                    continue;
                }
                const auto camera = m_cameraFrames.constFind(id);
                if (camera != m_cameraFrames.cend() && cameraPlacement(frame, camera.value()).contains(point)) {
                    return id;
                }
                const qsizetype visual = visualIndex(id);
                if (visual < 0 || !m_layers[visual].visible
                    || (!includeSharedCaptures && m_layers[visual].sharedCapture)) {
                    continue;
                }
                const QRectF rect(rects[static_cast<std::size_t>(visual)].translated(frame.topLeft()));
                if (rect.contains(sourceLayerTransform(rect, m_layers[visual].rotation)
                                      .inverted().map(QPointF(point)))) {
                    if (!m_layers[visual].sharedCapture) {
                        return id;
                    }
                    if (screen < 0) {
                        screen = id;
                    }
                }
            }
            return screen;
        }
        for (qsizetype index = m_layers.size(); index > 0; --index) {
            if (!m_layers[index - 1].visible
                || (!includeSharedCaptures && m_layers[index - 1].sharedCapture)) {
                continue;
            }
            const QRectF rect(rects[static_cast<std::size_t>(index - 1)].translated(frame.topLeft()));
            if (rect.contains(sourceLayerTransform(rect, m_layers[index - 1].rotation)
                                  .inverted().map(QPointF(point)))) {
                if (!m_layers[index - 1].sharedCapture) {
                    return index - 1 < m_layerIds.size() ? m_layerIds[index - 1] : index - 1;
                }
                if (screen < 0) {
                    screen = index - 1 < m_layerIds.size() ? m_layerIds[index - 1] : index - 1;
                }
            }
        }
        return screen;
    }

protected:
    void paintEvent(QPaintEvent* event) override
    {
        const QRect frame = frameRect();
        if (frame.isEmpty()) {
            QPainter background(this);
            background.fillRect(rect(), palette().color(QPalette::Window));
            background.end();
            QLabel::paintEvent(event);
            return;
        }
        // 正常绘制时直接把 D3D11 结果 Present 到控件 HWND。QWidget::grab()
        // 会把绘制重定向到 QPixmap；自动化用例用下面的测试专用开关走离屏路径。
        if (canPresentNativeFrame() && (!m_alreadyComposited || m_videoPixels)) {
            if (paintWithPreviewBackend(nullptr, frame, true)) {
                return;
            }
            if (m_gpuView && !m_d3d11PreviewUnavailable) {
                m_d3d11PreviewUnavailable = true;
                m_d3d11PreviewError = property("previewFallbackReason").toString();
            }
        }
        setProperty("previewDirectPresent", false);
        QPainter painter(this);
        painter.fillRect(rect(), palette().color(QPalette::Window));
        drawFrame(&painter);
        painter.setClipRect(rect());
        const QImage current = currentFrameImage();
        // Keep displaying the latest capture while a resize is being processed.
        painter.setRenderHint(QPainter::SmoothPixmapTransform,
                              current.size() != frame.size() * devicePixelRatioF());
        if (m_gpuView) {
            painter.fillRect(frame, Qt::black);
        } else if (m_alreadyComposited) {
            painter.drawImage(frame, current);
        } else if (!paintWithPreviewBackend(&painter, frame)) {
            const auto rects = sourceLayerRects(frame.size(), m_layers);
            const auto drawLayer = [&](qsizetype visual) {
                if (visual < 0 || visual >= m_layers.size() || !m_layers[visual].visible) {
                    return;
                }
                const QRect rect = rects[static_cast<std::size_t>(visual)].translated(frame.topLeft());
                if (rect.isEmpty()) {
                    return;
                }
                if (m_layers[visual].sharedCapture) {
                    painter.save();
                    painter.setWorldTransform(sourceLayerTransform(rect, m_layers[visual].rotation), true);
                    paintSourceImage(painter, rect, current, m_layers[visual].appearance);
                    painter.restore();
                    return;
                }
                painter.save();
                painter.setRenderHint(QPainter::SmoothPixmapTransform);
                painter.setWorldTransform(
                    sourceLayerTransform(QRectF(rect), m_layers[visual].rotation), true);
                if (m_layers[visual].text.isEmpty()) {
                    paintSourceLayer(painter, QRectF(rect), m_layers[visual]);
                } else {
                    const auto& cached = previewText(visual, rect.size(), painter.device()->devicePixelRatioF());
                    painter.drawImage(rect, cached.raster);
                }
                painter.restore();
            };
            const auto paintCamera = [&] {
                const QRect camera = cameraRect();
                if (!camera.isEmpty()) {
                    paintCameraImage(painter, camera, m_cameraImage, m_cameraOptions);
                }
            };
            const auto paintDrawing = [&] {
                if (!m_drawing || m_drawing->isVisible()) {
                    return;
                }
                const qreal pixelRatio = devicePixelRatioF();
                if (!annotationImageMatches(m_drawingImage, frame.size(), pixelRatio)) {
                    m_drawingImage = makeAnnotationImage(frame.size(), pixelRatio);
                    m_drawingOverflowImage = {};
                    m_drawingOverflowPreview.reset();
                    m_drawingOverflowFrameSize = {};
                    m_drawingStrokes = m_drawing->snapshot();
                    m_drawingBounds = annotationDirtyRect(m_drawingStrokes, frame.size(), false);
                    QPainter drawingPainter(&m_drawingImage);
                    paintAnnotationStrokes(drawingPainter, frame.size(), m_drawingStrokes);
                }
                painter.drawImage(frame.topLeft(), m_drawingImage);
                if (!QRect(QPoint(), frame.size()).contains(m_drawingBounds)) {
                    painter.save();
                    painter.setClipRegion(QRegion(rect()).subtracted(frame), Qt::IntersectClip);
                    painter.translate(frame.topLeft());
                    paintAnnotationStrokes(painter, frame.size(), m_drawingStrokes);
                    painter.restore();
                }
            };
            const auto paintScreen = [&] {
                if (!m_screenVisible) {
                    return;
                }
                const QRectF screen = screenRect();
                if (!screen.isEmpty()) {
                    painter.drawImage(screen, current, QRectF(current.rect()));
                }
            };
            if (!m_zOrder.isEmpty()) {
                painter.save();
                painter.setClipRect(frame, Qt::IntersectClip);
                painter.fillRect(frame, Qt::black);
                painter.setRenderHint(QPainter::SmoothPixmapTransform);
                const QList<bool> visible = visibleTokens(frame, rects);
                for (qsizetype i = 0; i < m_zOrder.size(); ++i) {
                    if (!visible[i]) continue;
                    const auto token = m_zOrder[i];
                    if (token >= 0) {
                        const auto camera = m_cameraFrames.constFind(token);
                        if (camera != m_cameraFrames.cend()) {
                            paintCameraImage(painter, cameraPlacement(frame, camera.value()),
                                             camera->image, camera->options);
                        } else {
                            drawLayer(visualIndex(token));
                        }
                    } else if (token == -1) {
                        paintCamera();
                    } else if (token == -2) {
                        paintDrawing();
                    } else if (token == -3) {
                        paintScreen();
                    }
                }
                painter.restore();
            } else {
                const QRectF screen = screenRect();
                if (screen != QRectF(frame)) {
                    painter.fillRect(frame, Qt::black);
                    painter.setRenderHint(QPainter::SmoothPixmapTransform);
                }
                if (!screen.isEmpty()) {
                    painter.drawImage(screen, current, QRectF(current.rect()));
                }
                for (qsizetype i = 0; i < m_layers.size(); ++i) {
                    if (m_layers[i].sharedCapture) {
                        drawLayer(i);
                    }
                }
                paintCamera();
                paintSourceLayers(painter, frame, m_layers, false);
                paintDrawing();
            }
        }
        paintOverlay(painter, frame);
    }

private:
    // 只绘制编辑手柄、选框边界和状态文字。主画面由合成后端（或回退的
    // QPainter）负责；直出 D3D11 时这里会被栅格化到一张透明叠层纹理。
    void paintOverlay(QPainter& painter, const QRect& frame)
    {
        painter.save();
        painter.setFont(font());
        painter.setClipRect(rect());
        if (!m_alreadyComposited) {
            const QColor selectedColor = palette().highlight().color();
            if (!m_snapGuides.lines.isEmpty()) {
                painter.save();
                painter.setRenderHint(QPainter::Antialiasing, false);
                QPen guide(selectedColor, 2, Qt::DashLine);
                guide.setCosmetic(true);
                guide.setCapStyle(Qt::FlatCap);
                guide.setDashPattern({3, 2});
                painter.setPen(guide);
                painter.drawLines(m_snapGuides.lines);
                if (m_snapGuides.angle) {
                    const QString text = QStringLiteral("%1°").arg(*m_snapGuides.angle, 0, 'f', 0);
                    QRectF label = painter.fontMetrics().boundingRect(text).adjusted(-5, -3, 5, 3);
                    label.moveTopLeft(m_snapGuides.lines.back().p2() + QPointF(8, 4));
                    label.moveLeft(std::clamp(label.x(), 0.0, std::max(0.0, width() - label.width())));
                    label.moveTop(std::clamp(label.y(), 0.0, std::max(0.0, height() - label.height())));
                    painter.fillRect(label, selectedColor);
                    painter.setPen(palette().highlightedText().color());
                    painter.drawText(label, Qt::AlignCenter, text);
                }
                painter.restore();
            }
            const QRect selected = layerRect(m_selected);
            if (!selected.isEmpty()) {
                painter.save();
                painter.setPen(QPen(selectedColor, 2));
                const auto corners = layerCorners(m_selected);
                painter.drawPolygon(corners);
                painter.setBrush(palette().highlight());
                for (const auto& corner : corners) {
                    painter.drawRect(QRectF(corner - QPointF(3, 3), QSizeF(6, 6)));
                }
                if (canRotate(m_selected)) {
                    const QPointF topCenter = (corners[0] + corners[1]) / 2.0;
                    const QPointF rotate = rotationHandle(m_selected);
                    painter.drawLine(topCenter, rotate);
                    painter.drawEllipse(rotate, 4, 4);
                }
                painter.restore();
            }
            const QRectF group = groupBounds();
            if (!group.isEmpty()) {
                painter.save();
                painter.setRenderHint(QPainter::Antialiasing);
                painter.setBrush(Qt::NoBrush);
                if (m_groupSelection.size() > 1) {
                    painter.setPen(QPen(selectedColor, 1, Qt::DashLine));
                    for (const auto& [kind, index] : m_groupSelection) {
                        const QRectF bounds = sourceBounds(kind, index);
                        if (!bounds.isEmpty() && index >= 0) {
                            painter.drawPolygon(layerCorners(index));
                        } else if (!bounds.isEmpty()) {
                            painter.drawRect(bounds);
                        }
                    }
                }
                if (m_groupSelection.size() > 1) {
                    // 编辑框按设备像素对齐，避免拖动时在相邻像素之间跳动。
                    const QTransform device = painter.deviceTransform();
                    const QRectF pixels = device.mapRect(group);
                    const QRectF aligned(QPointF(qRound(pixels.left()) + 0.5, qRound(pixels.top()) + 0.5),
                                         QPointF(qRound(pixels.right()) + 0.5, qRound(pixels.bottom()) + 0.5));
                    QPen border(selectedColor, 1);
                    border.setCosmetic(true);
                    painter.setPen(border);
                    painter.drawRect(device.inverted().mapRect(aligned));
                }
                painter.setPen(QPen(selectedColor, 2));
                painter.setBrush(selectedColor);
                for (const auto& corner : {group.topLeft(), group.topRight(),
                                           group.bottomRight(), group.bottomLeft()}) {
                    painter.drawRect(QRectF(corner - QPointF(3, 3), QSizeF(6, 6)));
                }
                if (groupCanRotate()) {
                    const QPointF handle = groupRotationHandle(group);
                    if (m_groupSelection.size() > 1) {
                        painter.drawLine(QPointF(handle.x(), group.top()), handle);
                    }
                    painter.drawEllipse(handle, 4, 4);
                }
                painter.restore();
            }
            if (!m_selectedLocked
                && (m_selectedSource == SourceKind::Camera
                    || (m_selectedSource == SourceKind::Screen && m_selected < 0))) {
                const QRectF bounds = m_selectedSource == SourceKind::Camera
                    ? QRectF(cameraRect()) : screenRect();
                if (!bounds.isEmpty()) {
                    painter.setPen(QPen(selectedColor, 2));
                    painter.drawRect(bounds);
                    painter.setBrush(selectedColor);
                    for (const auto corner :
                         {bounds.topLeft(), bounds.topRight(), bounds.bottomRight(), bounds.bottomLeft()}) {
                        painter.drawRect(QRectF(corner - QPointF(3, 3), QSizeF(6, 6)));
                    }
                }
            }
        }
        painter.setClipping(false);
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(palette().color(QPalette::Mid), 1));
        painter.drawRect(frame.adjusted(-1, -1, 0, 0));
        if (!m_status.isEmpty()) {
            const QRect canvas = frame.intersected(contentsRect());
            const QRect status(canvas.topLeft() + QPoint(8, 8),
                               QSize(fontMetrics().horizontalAdvance(m_status) + 16,
                                     fontMetrics().height() + 8));
            painter.fillRect(status, QColor(20, 20, 20, 210));
            painter.setPen(Qt::white);
            painter.drawText(status, Qt::AlignCenter, m_status);
        }
        painter.restore();
    }

    struct PreviewTextKey {
        QString text;
        QString fontFamily;
        QColor color;
        bool bold;
        bool background;
        QSize layoutSize;
        QSize pixelSize;
        HydrocapSourceAppearance appearance;
        bool operator==(const PreviewTextKey&) const = default;
    };

    struct PreviewTextImage {
        PreviewTextKey key;
        QImage raster;
        std::shared_ptr<const hydrocap::preview::Image> image;
    };

    PreviewTextImage& previewText(qsizetype visual, const QSize& size, qreal ratio)
    {
        const auto& layer = m_layers[visual];
        const QSize pixels(std::max(1, static_cast<int>(std::ceil(size.width() * ratio))),
                           std::max(1, static_cast<int>(std::ceil(size.height() * ratio))));
        PreviewTextKey key{layer.text, layer.fontFamily, layer.textColor, layer.bold,
                           layer.textBackground, layer.image.size(), pixels, layer.appearance};
        auto& cached = m_textImages[m_layerIds[visual]];
        if (cached.raster.isNull() || cached.key != key) {
            cached = {std::move(key), rasterizePreviewText(layer, pixels), {}};
            setProperty("previewTextRasterCount", property("previewTextRasterCount").toULongLong() + 1);
        }
        return cached;
    }

    [[nodiscard]] std::shared_ptr<const hydrocap::preview::Image> previewImage(const QImage& source)
    {
        if (source.isNull()) {
            return {};
        }
        const qint64 key = source.cacheKey();
        const auto existing = m_previewImages.constFind(key);
        if (existing != m_previewImages.constEnd()) {
            return existing.value();
        }
        auto converted = toPreviewImage(source);
        if (!converted) {
            return {};
        }
        if (m_previewImages.size() >= 64) {
            m_previewImages.clear();
        }
        m_previewImages.insert(key, converted);
        return converted;
    }

    // 主界面第一条场景驱动渲染路径：只描述“哪张图放在哪里”，合成、旋转、
    // 裁剪和混合交给 hydrocap::preview 后端。失败时返回 false，paintEvent
    // 会继续走原来的 QPainter 路径，不让预览因后端问题变空白。
    bool paintWithPreviewBackend(QPainter* painter, const QRect& frame, bool directDisplay = false)
    {
        if (property("_hydrocapForceLegacyPreview").toBool()) {
            setProperty("previewBackend", QStringLiteral("legacy"));
            setProperty("previewFallbackReason", QStringLiteral("legacy preview painter requested"));
            return false;
        }
        if (m_previewBackendPreference == HydrocapPreviewBackend::QPainter) {
            setProperty("previewBackend", QStringLiteral("legacy"));
            setProperty("previewFallbackReason", QString());
            return false;
        }
        const qreal ratio = std::max<qreal>(0.25, devicePixelRatioF());
        const int pixelWidth = std::max(1, static_cast<int>(std::ceil(width() * ratio)));
        const int pixelHeight = std::max(1, static_cast<int>(std::ceil(height() * ratio)));
        hydrocap::preview::Scene scene;
        scene.revision = ++m_previewRevision;
        scene.canvas = {pixelWidth, pixelHeight};
        scene.background = {0, 0, 0, 0};
        if (!m_zOrder.isEmpty()) {
            scene.clip = hydrocap::preview::Rect{float(frame.x() * ratio), float(frame.y() * ratio),
                                                  float(frame.width() * ratio), float(frame.height() * ratio)};
        }

        const auto geometry = [ratio](const QRectF& logical, qreal rotation = 0.0) {
            hydrocap::preview::Geometry result;
            result.destination = {
                static_cast<float>(logical.x() * ratio),
                static_cast<float>(logical.y() * ratio),
                static_cast<float>(logical.width() * ratio),
                static_cast<float>(logical.height() * ratio),
            };
            result.rotationDegrees = rotation;
            result.filter = hydrocap::preview::Filter::Bilinear;
            return result;
        };
        const auto append = [&scene](const std::shared_ptr<const hydrocap::preview::Image>& image,
                                     hydrocap::preview::Geometry placement) {
            if (!image || !image->valid() || placement.destination.empty()) {
                return false;
            }
            scene.items.push_back(std::make_shared<hydrocap::preview::ImageItem>(
                image, std::move(placement)));
            return true;
        };

        const auto appendFrame = [&](hydrocap::preview::Geometry placement) {
            if (directDisplay && m_gpuView && pixmap().isNull()) {
                scene.items.push_back(std::make_shared<hydrocap::preview::D3D11VideoItem>(
                    m_gpuView, placement));
                if (m_previewRings.empty()) {
                    return true;
                }
                const auto& dest = placement.destination;
                const QRectF layer(dest.x, dest.y, dest.width, dest.height);
                const auto transform = sourceLayerTransform(layer, placement.rotationDegrees);
                const QRectF sampled(placement.source.x * m_sourceSize.width(),
                                     placement.source.y * m_sourceSize.height(),
                                     placement.source.width * m_sourceSize.width(),
                                     placement.source.height * m_sourceSize.height());
                const qreal scaleX = dest.width / sampled.width();
                const qreal scaleY = dest.height / sampled.height();
                for (const auto& ring : m_previewRings) {
                    const QRectF visible = sampled.intersected(ring.bounds);
                    if (visible.isEmpty()) {
                        continue;
                    }
                    QRectF quad(dest.x + (visible.x() - sampled.x()) * scaleX,
                                dest.y + (visible.y() - sampled.y()) * scaleY,
                                visible.width() * scaleX, visible.height() * scaleY);
                    quad.moveCenter(transform.map(quad.center()));
                    auto ringPlacement = placement;
                    ringPlacement.destination = {static_cast<float>(quad.x()),
                                                 static_cast<float>(quad.y()),
                                                 static_cast<float>(quad.width()),
                                                 static_cast<float>(quad.height())};
                    ringPlacement.opacity *= ring.opacity;
                    auto parameters = ring.parameters;
                    parameters.offset.x += float(visible.x() - ring.bounds.x());
                    parameters.offset.y += float(visible.y() - ring.bounds.y());
                    parameters.extent = {float(visible.width()), float(visible.height())};
                    scene.items.push_back(std::make_shared<hydrocap::preview::D3D11ClickRingItem>(
                        ringPlacement, parameters));
                }
                return true;
            }
            if (directDisplay && m_videoPixels && pixmap().isNull()) {
                scene.items.push_back(std::make_shared<hydrocap::preview::D3D11VideoItem>(
                    m_videoPixels, hydrocap::preview::Size{m_sourceSize.width(), m_sourceSize.height()},
                    m_videoStride, placement));
                return true;
            }
            return append(framePreviewImage(), placement);
        };
        const QRectF frameLogical(frame);
        const auto rects = sourceLayerRects(frame.size(), m_layers);
        const auto addLayer = [&](qsizetype visual) {
            if (visual < 0 || visual >= m_layers.size() || !m_layers[visual].visible) {
                return true;
            }
            const QRect rect = rects[static_cast<std::size_t>(visual)].translated(frame.topLeft());
            if (rect.isEmpty()) {
                return true;
            }
            const auto& layer = m_layers[visual];
            if (layer.sharedCapture) {
                const auto image = sourceImagePlacement(rect, m_sourceSize.isEmpty() ? frame.size() : m_sourceSize,
                                                         layer.appearance);
                auto placement = geometry(image.destination, layer.rotation);
                placement.opacity = float(layer.appearance.opacity);
                placement.source = {float(image.source.x()), float(image.source.y()),
                                    float(image.source.width()), float(image.source.height())};
                return appendFrame(placement);
            }
            const bool textLayer = !m_layers[visual].text.isEmpty()
                && m_layers[visual].image.width() > 0 && m_layers[visual].image.height() > 0;
            const auto placement = geometry(QRectF(rect), m_layers[visual].rotation);
            if (!textLayer) {
                const auto image = sourceImagePlacement(rect, layer.image.size(), layer.appearance);
                auto imageGeometry = geometry(image.destination, layer.rotation);
                imageGeometry.opacity = float(layer.appearance.opacity);
                imageGeometry.source = {float(image.source.x()), float(image.source.y()),
                                        float(image.source.width()), float(image.source.height())};
                return append(previewImage(layer.image), imageGeometry);
            }
            auto& cached = previewText(visual, rect.size(), ratio);
            if (!cached.image) {
                cached.image = toPreviewImage(cached.raster);
            }
            return append(cached.image, placement);
        };
        const auto addScreen = [&] {
            if (!m_screenVisible) {
                return true;
            }
            const QRectF screen = screenRect();
            return screen.isEmpty() || appendFrame(geometry(screen));
        };
        const auto addCameraFrame = [&](const QRect& rect, const QImage& image,
                                        const HydrocapCameraOptions& options,
                                        std::uint64_t stream) {
            if (rect.isEmpty()) {
                return true;
            }
            auto placement = geometry(QRectF(rect));
            placement.mirrorX = options.mirror;
            placement.source = {float(options.crop.x()), float(options.crop.y()),
                                float(options.crop.width()), float(options.crop.height())};
            if (!directDisplay) {
                return append(previewImage(image), placement);
            }
            const auto format = image.format();
            const bool rgba = format == QImage::Format_RGBA8888
                || format == QImage::Format_RGBA8888_Premultiplied || format == QImage::Format_RGBX8888;
            const bool bgra = format == QImage::Format_RGB32
                || format == QImage::Format_ARGB32 || format == QImage::Format_ARGB32_Premultiplied;
            if (!rgba && !bgra) {
                return append(previewImage(image), placement);
            }
            auto retained = std::make_shared<const QImage>(image);
            auto pixels = std::shared_ptr<const std::uint8_t>(retained, retained->constBits());
            scene.items.push_back(std::make_shared<hydrocap::preview::D3D11VideoItem>(
                std::move(pixels), hydrocap::preview::Size{image.width(), image.height()},
                static_cast<unsigned>(image.bytesPerLine()), placement, stream, rgba));
            return true;
        };
        const auto addCamera = [&] {
            if (m_cameraImage.isNull()) {
                return true;
            }
            const QRect camera = cameraRect();
            return addCameraFrame(camera, m_cameraImage, m_cameraOptions, 1);
        };
        const auto addDrawing = [&] {
            if (!m_drawing || m_drawing->isVisible()) {
                return true;
            }
            const qreal drawingRatio = devicePixelRatioF();
            if (!annotationImageMatches(m_drawingImage, frame.size(), drawingRatio)) {
                m_drawingImage = makeAnnotationImage(frame.size(), drawingRatio);
                m_drawingOverflowImage = {};
                m_drawingOverflowPreview.reset();
                m_drawingStrokes = m_drawing->snapshot();
                m_drawingBounds = annotationDirtyRect(m_drawingStrokes, frame.size(), false);
                QPainter drawingPainter(&m_drawingImage);
                paintAnnotationStrokes(drawingPainter, frame.size(), m_drawingStrokes);
            }
            const bool overflow = !QRect(QPoint(), frame.size()).contains(m_drawingBounds);
            if (overflow) {
                const QSize canvasPixels(pixelWidth, pixelHeight);
                // 越界自由绘图缓存裁剪到画布范围，只在画布尺寸/偏移/笔画变化时重新栅格化，
                // 避免每帧重新分配整窗透明图并破坏预览后端纹理复用（docs/11 §12）。
                if (m_drawingOverflowImage.size() != canvasPixels
                    || m_drawingOverflowOrigin != frame.topLeft()
                    || m_drawingOverflowFrameSize != frame.size()
                    || !qFuzzyCompare(m_drawingOverflowRatio, ratio)
                    || !m_drawingOverflowPreview) {
                    QImage full(pixelWidth, pixelHeight, QImage::Format_ARGB32_Premultiplied);
                    if (full.isNull()) {
                        return false;
                    }
                    full.fill(Qt::transparent);
                    full.setDevicePixelRatio(ratio);
                    QPainter drawingPainter(&full);
                    drawingPainter.setClipRect(QRect(0, 0, width(), height()));
                    drawingPainter.translate(frame.topLeft());
                    paintAnnotationStrokes(drawingPainter, frame.size(), m_drawingStrokes);
                    drawingPainter.end();
                    m_drawingOverflowImage = std::move(full);
                    m_drawingOverflowOrigin = frame.topLeft();
                    m_drawingOverflowFrameSize = frame.size();
                    m_drawingOverflowRatio = ratio;
                    m_drawingOverflowPreview = toPreviewImage(m_drawingOverflowImage);
                }
                auto placement = geometry(QRectF(0, 0, width(), height()));
                placement.destination = {0.0f, 0.0f, static_cast<float>(pixelWidth),
                                         static_cast<float>(pixelHeight)};
                return append(m_drawingOverflowPreview, placement);
            }
            return append(previewImage(m_drawingImage), geometry(frameLogical));
        };

        bool complete = true;
        if (m_alreadyComposited) {
            complete = appendFrame(geometry(frameLogical));
        } else if (!m_zOrder.isEmpty()) {
            // 先同步一次外部 QPixmap 缓存，避免循环中 framePreviewImage() 触发 invalidateComposition() 清空 m_visibleTokens。
            if (!directDisplay || (!m_gpuView && !m_videoPixels) || !pixmap().isNull()) {
                (void)framePreviewImage();
            }
            const QList<bool> visible = visibleTokens(frame, rects);
            for (qsizetype i = 0; i < m_zOrder.size(); ++i) {
                if (!complete) {
                    break;
                }
                if (!visible[i]) continue;
                const auto token = m_zOrder[i];
                if (token >= 0) {
                    const auto camera = m_cameraFrames.constFind(token);
                    if (camera != m_cameraFrames.cend()) {
                        const QRect placement = cameraPlacement(frame, camera.value());
                        complete = addCameraFrame(placement, camera->image, camera->options,
                                                  static_cast<std::uint64_t>(token) + 2);
                    } else {
                        complete = addLayer(visualIndex(token));
                    }
                } else if (token == -1) {
                    complete = addCamera();
                } else if (token == -2) {
                    complete = addDrawing();
                } else if (token == -3) {
                    complete = addScreen();
                }
            }
        } else {
            complete = addScreen();
            for (qsizetype i = 0; complete && i < m_layers.size(); ++i) {
                if (m_layers[i].sharedCapture) {
                    complete = addLayer(i);
                }
            }
            if (complete) {
                complete = addCamera();
            }
            for (qsizetype i = 0; complete && i < m_layers.size(); ++i) {
                if (!m_layers[i].sharedCapture) {
                    complete = addLayer(i);
                }
            }
            if (complete) {
                complete = addDrawing();
            }
        }
        if (complete && directDisplay) {
            const QSize pixelSize(pixelWidth, pixelHeight);
            if (!m_overlayImage || m_overlayFrame != frame || m_overlayPixelSize != pixelSize
                || m_overlayRatio != ratio || m_overlayPalette != palette()
                || m_overlayFont != font() || m_overlayContents != contentsRect()) {
                QImage overlay(pixelSize, QImage::Format_ARGB32_Premultiplied);
                if (!overlay.isNull()) {
                    overlay.fill(Qt::transparent);
                    overlay.setDevicePixelRatio(ratio);
                    QPainter overlayPainter(&overlay);
                    paintOverlay(overlayPainter, frame);
                    overlayPainter.end();
                }
                m_overlayImage = toPreviewImage(overlay);
                m_overlayFrame = frame;
                m_overlayPixelSize = pixelSize;
                m_overlayRatio = ratio;
                m_overlayPalette = palette();
                m_overlayFont = font();
                m_overlayContents = contentsRect();
            }
            auto placement = geometry(QRectF(0, 0, width(), height()));
            placement.destination = {0.0f, 0.0f, static_cast<float>(pixelWidth),
                                     static_cast<float>(pixelHeight)};
            complete = append(m_overlayImage, placement);
        }
        if (!complete) {
            const QString reason = QStringLiteral("preview backend could not convert a scene item");
            setProperty("previewBackend", QStringLiteral("legacy"));
            setProperty("previewFallbackReason", reason);
            return false;
        }

        QString fallbackReason;
        const auto appendFallback = [&fallbackReason](const QString& reason) {
            if (fallbackReason.isEmpty()) {
                fallbackReason = reason;
            } else if (!fallbackReason.contains(reason)) {
                fallbackReason += QStringLiteral("; ") + reason;
            }
        };
        const auto present = [&](const hydrocap::preview::Image& image, const QString& backend) {
            if (!painter) {
                return false;
            }
            setProperty("previewDirectPresent", false);
            QImage output = fromPreviewImage(image);
            if (output.isNull()) {
                return false;
            }
            output.setDevicePixelRatio(ratio);
            painter->fillRect(frame, Qt::black);
            painter->drawImage(QPoint(0, 0), output);
            setProperty("previewBackend", backend);
            setProperty("previewFallbackReason", fallbackReason);
            setProperty("previewRenderCount", property("previewRenderCount").toULongLong() + 1);
            return true;
        };

        if (m_previewBackendPreference == HydrocapPreviewBackend::Gpu) {
            if (!m_d3d11PreviewUnavailable) {
                QString error;
                const bool forceFailure = property("_hydrocapForceD3D11Failure").toBool();
                if (forceFailure) {
                    error = QStringLiteral("D3D11 preview failed: forced unavailable for test");
                } else {
                    if (!m_d3d11PreviewBackend->initialized()) {
                        if (const auto initError = m_d3d11PreviewBackend->initialize(); initError) {
                            error = QStringLiteral("D3D11 preview initialization failed: ")
                                + QString::fromStdString(initError.message);
                        }
                    }
                    if (error.isEmpty() && directDisplay) {
                        if (const auto swapError = m_d3d11PreviewBackend->initializeSwapChain(
                                reinterpret_cast<HWND>(winId()), {pixelWidth, pixelHeight});
                            swapError) {
                            error = QStringLiteral("D3D11 preview swap chain failed: ")
                                + QString::fromStdString(swapError.message);
                        } else if (const auto presentError =
                                       m_d3d11PreviewBackend->renderToSwapChain(scene);
                                   presentError) {
                            error = QStringLiteral("D3D11 preview present failed [%1]: %2")
                                .arg(static_cast<int>(presentError.code))
                                .arg(QString::fromStdString(presentError.message));
                        } else {
                            setProperty("previewBackend", QStringLiteral("d3d11"));
                            setProperty("previewFallbackReason", fallbackReason);
                            setProperty("previewRenderCount",
                                        property("previewRenderCount").toULongLong() + 1);
                            setProperty("previewDirectPresent", true);
                            m_d3d11PreviewError.clear();
                            return true;
                        }
                    } else if (error.isEmpty()) {
                        auto rendered = m_d3d11PreviewBackend->render(scene);
                        if (!rendered.ok()) {
                            error = QStringLiteral("D3D11 preview render failed: ")
                                + QString::fromStdString(rendered.error.message);
                        } else if (present(rendered->image, QStringLiteral("d3d11"))) {
                            m_d3d11PreviewError.clear();
                            return true;
                        } else {
                            error = QStringLiteral("D3D11 preview returned invalid pixels");
                        }
                    }
                }
                if (!error.isEmpty()) {
                    fallbackReason = error;
                    if (!forceFailure) {
                        // 只回退一次：初始化或渲染失败后，后续帧直接使用 CPU，避免每帧重试失败的设备。
                        m_d3d11PreviewUnavailable = true;
                        m_d3d11PreviewError = error;
                    }
                }
            }
            if (fallbackReason.isEmpty()) {
                fallbackReason = m_d3d11PreviewError;
            }
        }

        if (directDisplay) {
            setProperty("previewFallbackReason", fallbackReason);
            return false;
        }
        QString cpuError;
        if (property("_hydrocapForceCpuFailure").toBool()) {
            cpuError = QStringLiteral("CPU preview failed: forced unavailable for test");
        } else if (!directDisplay && m_compositionCacheValid
                   && m_cachedPreviewRevision == m_compositionRevision && m_cachedPreviewImage
                   && present(*m_cachedPreviewImage, QStringLiteral("cpu"))) {
            return true;
        } else {
            auto rendered = m_cpuPreviewBackend.render(scene);
            if (!rendered.ok()) {
                cpuError = QStringLiteral("CPU preview render failed: ")
                    + QString::fromStdString(rendered.error.message);
            } else {
                setProperty("previewCpuRenderCount",
                            property("previewCpuRenderCount").toULongLong() + 1);
                auto cached = std::make_shared<const hydrocap::preview::Image>(
                    std::move(rendered->image));
                if (present(*cached, QStringLiteral("cpu"))) {
                    m_cachedPreviewImage = std::move(cached);
                    m_cachedPreviewRevision = m_compositionRevision;
                    m_compositionCacheValid = true;
                    m_previewBackendError.clear();
                    return true;
                }
                cpuError = QStringLiteral("CPU preview returned invalid pixels");
            }
        }
        appendFallback(cpuError);
        m_previewBackendError = fallbackReason;
        setProperty("previewBackend", QStringLiteral("legacy"));
        setProperty("previewFallbackReason", fallbackReason);
        return false;
    }

    [[nodiscard]] qsizetype visualIndex(qsizetype layer) const
    {
        return layer >= 0 ? m_layerIds.indexOf(layer) : -1;
    }

    QList<HydrocapSourceLayerVisual> m_layers;
    QList<qsizetype> m_layerIds;
    QList<qsizetype> m_zOrder;
    PreviewSnapGuides m_snapGuides;
    mutable QRect m_visibilityFrame;
    mutable QList<bool> m_visibleTokens;
    qsizetype m_selected{-1};
    SourceKind m_selectedSource{SourceKind::Screen};
    bool m_selectedLocked{false};
    QList<std::pair<SourceKind, qsizetype>> m_groupSelection;
    bool m_alreadyComposited{false};
    bool m_screenVisible{true};
    QRectF m_screenPlacement{0, 0, 1, 1};
    QSize m_sourceSize;
    QString m_status;
    QImage m_cameraImage;
    QHash<qsizetype, CameraFrame> m_cameraFrames;
    QHash<qsizetype, QImage> m_liveScreens;
    HydrocapCameraOptions m_cameraOptions;
    HydrocapAnnotationOverlay* m_drawing{nullptr};
    QImage m_drawingImage;
    QImage m_drawingOverflowImage;
    std::shared_ptr<const hydrocap::preview::Image> m_drawingOverflowPreview;
    QPoint m_drawingOverflowOrigin;
    QSize m_drawingOverflowFrameSize;
    qreal m_drawingOverflowRatio{0.0};
    QRect m_drawingBounds;
    std::vector<HydrocapAnnotationStroke> m_drawingStrokes;
    hydrocap::preview::CpuRenderBackend m_cpuPreviewBackend;
    std::unique_ptr<hydrocap::preview::D3D11RenderBackend> m_d3d11PreviewBackend =
        std::make_unique<hydrocap::preview::D3D11RenderBackend>();
    HydrocapPreviewBackend m_previewBackendPreference{HydrocapPreviewBackend::Gpu};
    bool m_d3d11PreviewUnavailable{false};
    QString m_d3d11PreviewError;
    QHash<qint64, std::shared_ptr<const hydrocap::preview::Image>> m_previewImages;
    QHash<qsizetype, PreviewTextImage> m_textImages;
    std::shared_ptr<const hydrocap::preview::Image> m_immutableFrame;
    struct PreviewClickRing {
        QRect bounds;
        hydrocap::preview::D3D11ClickRing parameters;
        float opacity;
    };
    std::optional<capture::HydrocapGrabRegion> m_clickRegion;
    HWND m_clickWindow{nullptr};
    std::uint32_t m_clickDurationMs{0};
    std::vector<PreviewClickRing> m_previewRings;
    std::shared_ptr<ID3D11ShaderResourceView> m_gpuView;
    std::shared_ptr<const std::uint8_t> m_videoPixels;
    unsigned m_videoStride{0};
    QImage m_nativeFrameImage;
    std::shared_ptr<const hydrocap::preview::Image> m_overlayImage;
    QRect m_overlayFrame;
    QRect m_overlayContents;
    QSize m_overlayPixelSize;
    qreal m_overlayRatio{0};
    QPalette m_overlayPalette;
    QFont m_overlayFont;
    qreal m_frameImageDpr{1.0};
    mutable QImage m_externalFrameImage;
    mutable qint64 m_externalFrameKey{0};
    std::shared_ptr<const hydrocap::preview::Image> m_externalPreviewImage;
    qint64 m_externalPreviewKey{0};
    std::uint64_t m_previewRevision{0};
    std::uint64_t m_compositionRevision{0};
    std::uint64_t m_cachedPreviewRevision{0};
    std::shared_ptr<const hydrocap::preview::Image> m_cachedPreviewImage;
    bool m_compositionCacheValid{false};
    QString m_previewBackendError;
};

QString recoveryCommandHint(const QString& directory)
{
    // 路径加引号：Windows 下的视频库路径可能带空格，这条命令要能直接复制粘贴。
    return QStringLiteral("hydrocap_cli --recover --rename --dir \"%1\"")
        .arg(QDir::toNativeSeparators(directory));
}

HydrocapMainWindow::HydrocapMainWindow(runtime::HydrocapRuntime& runtime, HydrocapSettingsStore settingsStore,
                                   HydrocapLoadedSettings loaded,
                                   capture::HydrocapClickHotspot& clickHotspot, QWidget* parent)
    : QMainWindow(parent)
    , m_runtime(runtime)
    , m_settingsStore(std::move(settingsStore))
    , m_clickHotspot(clickHotspot)
{
    // 程序常驻托盘：主窗口隐藏后，关闭播放器/剪辑窗口不能再让 Qt 因"最后一个窗口关闭"
    // 自动退出进程。退出只走菜单/托盘的 quitApplication()。
    QApplication::setQuitOnLastWindowClosed(false);
    m_controller = new HydrocapSessionController(runtime, this);
    m_targetFollowTimer.setSingleShot(true);
    m_targetFollowTimer.setInterval(16);
    connect(&m_targetFollowTimer, &QTimer::timeout, this,
            &HydrocapMainWindow::followTargetGeometry);
    buildUi();
    buildMenu();
    buildTray();
    connectSignals();

    HydrocapSettingsStore inactiveStore(m_settingsStore.path(), QStringLiteral("inactiveSources"));
    m_inactiveSources = inactiveStore.hasSavedSettings() ? inactiveStore.load() : loaded.settings;
    const auto& layers = loaded.settings.fullSourceLayers;
    m_hiddenSources = loaded.settings.fullHiddenSources;
    m_lockedSources = loaded.settings.fullLockedSources;
    m_screenSourceEnabled = loaded.settings.fullScreenEnabled;
    m_previewLabel->setScreenVisible(!sourceHidden(SourceKind::Screen));
    m_screenPlacement = loaded.settings.fullScreenPlacement;
    m_previewLabel->setScreenPlacement(m_screenPlacement);
    for (qsizetype index = 0; index + 1 < layers.size(); index += 2) {
        const auto& value = layers[index + 1];
        const auto properties = QJsonDocument::fromJson(
            loaded.settings.fullSourceProperties.value(index / 2).toUtf8()).object();
        std::optional<QPointF> position;
        const auto coords = loaded.settings.fullSourcePositions.value(index / 2).split(',');
        if (coords.size() == 2) {
            bool validX = false;
            bool validY = false;
            const double x = coords[0].toDouble(&validX);
            const double y = coords[1].toDouble(&validY);
            if (validX && validY && std::isfinite(x) && std::isfinite(y)) {
                position = QPointF(std::clamp(x, -8.0, 8.0), std::clamp(y, -8.0, 8.0));
            }
        }
        SourceLayer layer{};
        layer.appearance = loadAppearance(properties.value(QStringLiteral("appearance")).toObject());
        layer.drawingLocked = properties.value(QStringLiteral("drawingLocked")).toBool();
        bool knownKind = false;
        const auto kind = sourceKindFromKey(layers[index], &knownKind);
        if (!knownKind) {
            continue;
        }
        if (!sourceIsLayerKind(kind)) {
            // 非画面图层保存的是该来源的独立参数；旧版本写下的伪图层没有配置，
            // 仍然丢弃，但它们现在是真正可录制的额外来源。
            const QJsonDocument config = QJsonDocument::fromJson(value.toUtf8());
            if (!config.isObject()) {
                continue;
            }
            layer.kind = kind;
            layer.value = value;
            layer.position = position;
            layer.scale = std::clamp(properties.value(QStringLiteral("scale")).toDouble(1.0), 0.15, 6.0);
            layer.rotation = std::remainder(properties.value(QStringLiteral("rotation")).toDouble(), 360.0);
            layer.hidden = properties.value(QStringLiteral("hidden")).toBool();
            layer.locked = properties.value(QStringLiteral("locked")).toBool();
            layer.name = properties.value(QStringLiteral("name")).toString();
            if (layer.name.isEmpty()) {
                layer.name = sourceDefaultName(kind);
            }
            m_sourceLayers.append(std::move(layer));
            continue;
        }
        layer.kind = kind;
        layer.value = value;
        layer.position = position;
        layer.scale = std::clamp(properties.value(QStringLiteral("scale")).toDouble(1.0), 0.15, 6.0);
        layer.rotation = std::remainder(properties.value(QStringLiteral("rotation")).toDouble(), 360.0);
        layer.hidden = properties.value(QStringLiteral("hidden")).toBool();
        layer.locked = properties.value(QStringLiteral("locked")).toBool();
        if (kind == SourceKind::Text && !value.isEmpty()) {
            layer.name = tr("文字 · %1").arg(value.section('\n', 0, 0).left(32));
            layer.fontFamily = properties.value(QStringLiteral("font")).toString();
            const QColor color(properties.value(QStringLiteral("color")).toString());
            layer.textColor = color.isValid() ? color : QColor(Qt::white);
            layer.bold = properties.value(QStringLiteral("bold")).toBool();
            layer.textBackground = properties.value(QStringLiteral("background")).toBool(true);
            layer.image = renderSourceTextImage(value, layer.fontFamily, layer.textColor, layer.bold,
                layer.textBackground, layer.appearance.fontPixels, layer.appearance.lineHeight);
        } else if (kind == SourceKind::Image) {
            layer.name = QFileInfo(value).fileName();
            layer.image = loadSourceImage(value);
        } else if (kind == SourceKind::Screen) {
            layer.id = properties.value(QStringLiteral("id")).toString();
            if (layer.id.isEmpty()) {
                layer.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            }
            layer.name = properties.value(QStringLiteral("name")).toString();
            if (layer.name.isEmpty()) {
                layer.name = layer.value.isEmpty() ? tr("屏幕采集副本") : tr("屏幕采集");
            }
            layer.rotation = 0;
        } else {
            layer.name = properties.value(QStringLiteral("name")).toString();
            if (layer.name.isEmpty()) {
                layer.name = sourceDefaultName(kind);
            }
        }
        m_sourceLayers.append(std::move(layer));
    }
    m_previewDrawingEnabled = loaded.settings.fullDrawingEnabled;
    loadSourceOrder(loaded.settings.fullSourceOrder);
    if (m_previewDrawingEnabled) {
        ensurePreviewDrawing();
        m_previewDrawing->replaceStrokes(decodeDrawing(loaded.settings.fullDrawingStrokes));
    }
    // 先填那些不依赖设备枚举的控件，再枚举设备，最后按 id 恢复目标与音频设备——
    // 顺序反过来的话，`refreshDevices()` 会把刚选好的目标换回默认项。
    applySettings(loaded.settings);
    ensureFloatingBar();
    // 窗口录制时目标可能被拖动/缩放，覆盖层要跟着走；200ms 一次足够跟手，也不至于
    // 像逐帧轮询那样白白占 CPU。
    m_annotationFollowTimer = new QTimer(this);
    m_annotationFollowTimer->setInterval(200);
    connect(m_annotationFollowTimer, &QTimer::timeout, this, [this] {
        if (m_annotationActive) {
            placeAnnotationWindows();
        }
    });
    refreshDevices();
    restoreDeviceSelection(loaded.settings);
    migrateScreenSource();
    refreshSourceList();
    applyState(port::HydrocapSessionState::Idle);

    // 居中并夹到当前屏可用区：窗口位置不落盘，默认由 Qt/系统摆放时可能落在屏幕右下、
    // 右半边（含"高级/设置"按钮）在屏外。
    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        const QRect area = screen->availableGeometry();
        const QSize wanted(qMin(width(), area.width() - 40), qMin(height(), area.height() - 40));
        resize(wanted);
        move(area.center() - QPoint(wanted.width() / 2, wanted.height() / 2));
    }

    // 配置文件读失败（不是"还没存过"）时要让人看见，否则用户改完参数重启发现没生效，
    // 只会怀疑是不是没点到保存。
    if (!registerCaptureShortcuts(loaded.settings.screenshotShortcut, loaded.settings.recordingShortcut,
                                  loaded.settings.inputActivityShortcut, true)) {
        setHint(tr("部分全局快捷键无法注册，请在设置中检查或修改。"));
    } else {
        setHint(loaded.error);
    }
}

HydrocapMainWindow::~HydrocapMainWindow()
{
    closeAllScreenshotPins();
    if (QGuiApplication::platformName() == QStringLiteral("windows")) {
        const auto window = reinterpret_cast<HWND>(winId());
        UnregisterHotKey(window, kScreenshotHotkey);
        UnregisterHotKey(window, kRecordingHotkey);
    }
    m_previewRefreshTimer->stop();
    stopCameraOverlay();
    stopPreviewCapture();
    m_previewWatcher->waitForFinished();
    // 预览窗口没有父对象（见 syncPipWindow 的注释），这里显式释放，免得关掉主窗口后
    // 屏幕上还挂着一块它的画面。
    delete m_pipWindow;
    m_pipWindow = nullptr;
    // 后台截图可能还在用 runtime 抓帧；先等它结束再释放窗口与 runtime，
    // 否则任务线程会在退出时踩到已经销毁的对象。
    if (m_screenshotWatcher != nullptr && m_screenshotWatcher->isRunning()) {
        m_screenshotWatcher->waitForFinished();
    }
    // 后台 prepare 正在访问控制器；不等它结束就放控制器，任务线程会踩到已销毁对象。
    if (m_prepareWatcher != nullptr && m_prepareWatcher->isRunning()) {
        m_prepareWatcher->waitForFinished();
    }

    // 先摘 WinEvent 钩子：系统可能在回调里还拿着这个对象的指针，销毁控件之后
    // 再摘就更危险；摘钩子本身会等回调返回。
    m_targetFollowTimer.stop();
    stopCountdownWindowWatch();

    // 标注覆盖层与绘制工具条都是无父顶层窗口。先停跟随定时器，再显式收掉
    // 工具条，最后释放覆盖层，避免定时器或父子析构顺序摸到悬空指针。
    if (m_annotationFollowTimer != nullptr) {
        m_annotationFollowTimer->stop();
    }
    delete m_annotationToolbar;
    m_annotationToolbar = nullptr;
    if (m_annotation != nullptr) {
        m_annotation->end();
        m_annotation->hide();
        m_annotation.reset();
    }

    // 悬浮条与倒计时是**没有父窗口**的顶层工具窗（见 buildUi()/ensureFloatingBar()），
    // 不会随 QObject 父子关系自动删；这里显式收掉，避免退出后还留着两个空壳窗口。
    delete m_regionFrameOverlay;
    m_regionFrameOverlay = nullptr;
    delete m_countdownOverlay;
    m_countdownOverlay = nullptr;
    delete m_floatingBar;
    m_floatingBar = nullptr;
    // 播放器和独立剪辑窗口都是没有 owner 的独立顶层窗口（见 openRecording()），
    // 不会随主窗口的父子关系销毁，这里显式释放。
    delete m_playerPage;
    m_playerPage = nullptr;
}

void HydrocapMainWindow::buildUi()
{
    setWindowTitle(tr("hydrocap — 屏幕录制"));
    setMinimumSize(400, 330);
    // 简洁模式是一个小工具；先按 480 宽摆，内容不够时布局会自己撑开。
    // 高级模式在 setAdvancedMode() 里切到更大的尺寸。
    resize(480, 360);

    // 每个控件都挂一个 objectName：窗口层测试靠 findChild<T>(name) 定位它们
    // （成员是私有的，测试不该为此把界面结构暴露到头文件里），同时也是以后挂
    // QSS、写 UI 自动化脚本的锚点。名字用 camelCase，与成员名对应。
    auto* central = new QWidget(this);
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(18, 14, 18, 14);
    root->setSpacing(12);

    // ── 顶栏：标题 + 两个工具按钮 ──────────────────────────────
    // 简洁模式是一个小工具：这里不放任何录制参数，只留"切高级"和"设置"两个图标。
    auto* headerRow = new QHBoxLayout();
    auto* titleLabel = new QLabel(tr("屏幕录制"), central);
    QFont titleFont = titleLabel->font();
    titleFont.setPointSize(titleFont.pointSize() + 2);
    titleFont.setBold(true);
    titleLabel->setFont(titleFont);
    m_modeButton = new HydrocapIconToolButton(central);
    m_modeButton->setObjectName(QStringLiteral("modeButton"));
    m_modeButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_modeButton->setFixedSize(30, 30);
    m_modeButton->setIcon(icon(HydrocapIcon::Expand));
    m_modeButton->setToolTip(tr("切换到高级模式"));
    m_settingsButton = new HydrocapIconButton(central);
    m_settingsButton->setObjectName(QStringLiteral("settingsButton"));
    m_settingsButton->setIcon(icon(HydrocapIcon::Settings));
    m_settingsButton->setFixedSize(30, 30);
    m_settingsButton->setToolTip(tr("打开设置（帧率、画质、音源、输出等）"));
    m_settingsButton->setAccessibleName(tr("设置"));
    headerRow->addWidget(titleLabel);
    headerRow->addStretch(1);
    headerRow->addWidget(m_modeButton);
    headerRow->addWidget(m_settingsButton);
    root->addLayout(headerRow);

    m_workspaceLayout = root;
    m_previewBox = new QWidget(central);
    m_previewBox->setObjectName(QStringLiteral("previewBox"));
    auto* previewLayout = new QVBoxLayout(m_previewBox);
    previewLayout->setContentsMargins(0, 0, 0, 0);
    m_previewLabel = new PreviewCanvas(m_previewBox);
    m_previewLabel->setObjectName(QStringLiteral("previewLabel"));
    m_previewLabel->setAlignment(Qt::AlignCenter);
    m_previewLabel->setMinimumSize(320, 180);
    m_previewLabel->setContentsMargins(14, 14, 14, 14);
    m_previewLabel->setStyleSheet(QStringLiteral("QLabel#previewLabel { background: palette(window); color: palette(mid); }"));
    m_previewLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    m_previewLabel->setText(tr("正在获取画面…"));
    m_previewLabel->installEventFilter(this);
    m_previewLabel->setMouseTracking(true);
    m_previewLabel->setPreviewBackend(m_previewBackend);
    previewLayout->addWidget(m_previewLabel, 1);
    root->addWidget(m_previewBox, 1);

    // 参数面板
    auto* paramsBox = new QWidget(central);
    auto* form = new QFormLayout(paramsBox);
    form->setLabelAlignment(Qt::AlignLeft);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    m_paramsForm = form;

    // 录制模式一行：下拉只切模式，"选择…"按模式决定框区域还是选窗口。
    m_targetCombo = new HydrocapComboBox(paramsBox);
    m_targetCombo->setObjectName(QStringLiteral("targetCombo"));
    m_targetCombo->setMinimumWidth(150);
    m_selectButton = new HydrocapFlatButton(tr("选择…"), paramsBox);
    m_selectButton->setObjectName(QStringLiteral("selectTargetButton"));
    m_selectButton->setIcon(icon(HydrocapIcon::Crop));
    m_selectButton->setMinimumWidth(72);
    m_refreshTargetsButton = new HydrocapFlatButton(tr("刷新"), paramsBox);
    m_refreshTargetsButton->setObjectName(QStringLiteral("refreshTargetsButton"));
    m_refreshTargetsButton->setIcon(icon(HydrocapIcon::Refresh));
    auto* modeRow = new QHBoxLayout();
    m_sourceRow = modeRow;
    modeRow->setContentsMargins(0, 0, 0, 0);
    modeRow->setSpacing(6);
    modeRow->addWidget(m_targetCombo, 1);
    modeRow->addWidget(m_selectButton);
    modeRow->addWidget(m_refreshTargetsButton);
    form->addRow(tr("录制范围"), modeRow);

    m_regionFrameCheck = new QCheckBox(tr("显示录制范围提示框（不会被录制）"), paramsBox);
    m_regionFrameCheck->setObjectName(QStringLiteral("regionFrameCheck"));
    m_regionFrameCheck->setChecked(true);
    m_regionFrameCheck->setToolTip(
        tr("在整屏、区域、窗口录制时沿实际录制范围显示；提示框已排除出画面捕获，不会进入录制的视频。"));
    form->addRow(QString(), m_regionFrameCheck);

    m_resolutionRow = new HydrocapResolutionRow(paramsBox);
    form->addRow(tr("分辨率"), m_resolutionRow);

    // 原生/输出尺寸提示紧跟在"分辨率"下面，避免它孤零零漂在表单最底部。
    m_resolutionLabel = new QLabel(paramsBox);
    m_resolutionLabel->setObjectName(QStringLiteral("resolutionLabel"));
    m_resolutionLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_resolutionLabel->setMinimumWidth(80);
    m_resolutionLabel->setToolTip(
        tr("采集端按原始像素抓取画面，输出按\"分辨率\"缩放；区域框选仅改变采集范围。"));
    form->addRow(QString(), m_resolutionLabel);

    m_fpsCombo = new HydrocapComboBox(paramsBox);
    m_fpsCombo->setObjectName(QStringLiteral("fpsCombo"));
    // 候选值与默认项都从 `g_frameRates` / `g_defaultFrameRate` 取，不写死序号：
    // 插一个帧率进表，序号会整体挪位，而写死的 3 不报错，只会把默认换成别的帧率。
    for (const int fps : g_frameRates) {
        m_fpsCombo->addItem(tr("%1 fps").arg(fps), fps);
    }
    m_fpsCombo->setCurrentIndex(m_fpsCombo->findData(g_defaultFrameRate));

    m_qualityCombo = new HydrocapComboBox(paramsBox);
    m_qualityCombo->setObjectName(QStringLiteral("qualityCombo"));
    // 档位顺序与每档的 CRF 都来自 `g_qualityLevels`：项数据就是 CRF，取值时不必再查表。
    // 文案留在窗口里，因为 `tr()` 要落在窗口这个翻译上下文上。
    // 这里必须用 C 数组推长度：`std::array<QString, N>` 的元素个数写在类型里，
    // 少写一个标签会被值初始化成空 QString，编译和"size() 相等"的断言都过得去，
    // 界面上就多一个空白项。C 数组的长度由初始化器决定，`std::size` 才查得出来。
    const QString qualityLabels[]{
        tr("高质量"), tr("标准"), tr("小体积"), tr("自定义码率")};
    static_assert(std::size(qualityLabels) == g_qualityLevels.size(),
                  "档位文案与 CRF 表条数必须一致");
    for (std::size_t i = 0; i < g_qualityLevels.size(); ++i) {
        m_qualityCombo->addItem(qualityLabels[i], g_qualityLevels[i]);
    }
    m_qualityCombo->setCurrentIndex(g_defaultQualityLevel);

    m_bitrateSpin = new QSpinBox(paramsBox);
    m_bitrateSpin->setObjectName(QStringLiteral("bitrateSpin"));
    m_bitrateSpin->setRange(500, 100000);
    m_bitrateSpin->setSingleStep(500);
    m_bitrateSpin->setValue(g_defaultBitrateKbps);
    m_bitrateSpin->setSuffix(tr(" kbps"));
    m_bitrateSpin->setEnabled(false); // 只有"自定义码率"才启用

    m_audioModeCombo = new HydrocapComboBox(paramsBox);
    m_audioModeCombo->setObjectName(QStringLiteral("audioModeCombo"));
    m_audioModeCombo->addItem(tr("不录制声音"), static_cast<int>(HydrocapAudioMode::None));
    m_audioModeCombo->addItem(tr("麦克风"), static_cast<int>(HydrocapAudioMode::Microphone));
    m_audioModeCombo->addItem(tr("系统声音"), static_cast<int>(HydrocapAudioMode::System));
    // 混音：两路同时采、在会话里相加成一条音轨（FR-B3-3）。放最后不影响旧配置里
    // 已存的 0/1/2 取值。
    m_audioModeCombo->addItem(tr("麦克风 + 系统声音"), static_cast<int>(HydrocapAudioMode::Mix));

    m_audioDeviceCombo = new HydrocapComboBox(paramsBox);
    m_audioDeviceCombo->setObjectName(QStringLiteral("audioDeviceCombo"));
    m_audioDeviceCombo->setEnabled(false);

    m_audioDevice2Combo = new HydrocapComboBox(paramsBox);
    m_audioDevice2Combo->setObjectName(QStringLiteral("audioDevice2Combo"));
    m_audioDevice2Combo->setEnabled(false);

    m_volumeSlider = new QSlider(Qt::Horizontal, paramsBox);
    m_volumeSlider->setObjectName(QStringLiteral("volumeSlider"));
    m_volumeSlider->setRange(0, 200);
    m_volumeSlider->setValue(100);
    m_volumeLabel = new QLabel(tr("100%"), paramsBox);
    m_volumeLabel->setObjectName(QStringLiteral("volumeLabel"));
    auto* volumeRow = new QHBoxLayout();
    volumeRow->addWidget(m_volumeSlider, 1);
    volumeRow->addWidget(m_volumeLabel);
    m_volumeRow = volumeRow;

    m_cursorCheck = new QCheckBox(tr("画面中显示鼠标指针"), paramsBox);
    m_cursorCheck->hide();
    m_cursorCheck->setObjectName(QStringLiteral("cursorCheck"));
    m_cursorCheck->setChecked(true);

    // 抓取方式：两种后端并存，用户可自行指定。
    // 默认"自动"：DXGI 能用就用，用不了静默回落 GDI。显式选 DXGI 而环境不支持时
    // 开始录制会明确报错而不是偷偷换回 GDI，否则"为什么还是这么卡"会查不出原因。
    m_backendCombo = new HydrocapComboBox(paramsBox);
    m_backendCombo->setObjectName(QStringLiteral("backendCombo"));
    m_backendCombo->addItem(tr("自动（优先系统捕获）"),
                            static_cast<int>(config::HydrocapCaptureBackend::Auto));
    m_backendCombo->addItem(tr("系统捕获 WGC（推荐）"),
                            static_cast<int>(config::HydrocapCaptureBackend::Wgc));
    m_backendCombo->addItem(tr("桌面复制 DXGI"),
                            static_cast<int>(config::HydrocapCaptureBackend::Dxgi));
    m_backendCombo->addItem(tr("GDI（兼容性优先）"),
                            static_cast<int>(config::HydrocapCaptureBackend::Gdi));
    m_backendCombo->setToolTip(
        tr("WGC 为系统提供的捕获接口，可降低双显卡、远程桌面和游戏画面出现黑屏的概率。\n"
           "DXGI 使用桌面复制，速度最快，但同一块屏幕同时最多支持 4 个程序复制，"
           "双显卡设备上也可能录出全黑画面。\n"
           "GDI 兼容性最好，但高分辨率下帧率较低。\n"
           "自动：依次尝试 WGC、DXGI、GDI，采用首个可用接口。"));

    // 编码方式：自动是"按目标负载选"，不是"永远选硬件"。软件编码器打开只要几十毫秒，
    // 硬件编码器每帧更快但初始化要 1~3 秒；30fps 档两者实际帧率相同（29.3 vs 29.5），
    // 所以默认软件优先。显式选了软件/硬件却一个都打不开时报告失败，不偷偷换另一类。
    m_encoderCombo = new HydrocapComboBox(paramsBox);
    m_encoderCombo->setObjectName(QStringLiteral("encoderCombo"));
    m_encoderCombo->addItem(tr("自动（30fps 软件优先，60fps 硬件优先）"),
                            static_cast<int>(port::HydrocapEncoderPreference::Auto));
    m_encoderCombo->addItem(tr("软件编码（启动较快，CPU 占用较高）"),
                            static_cast<int>(port::HydrocapEncoderPreference::Software));
    m_encoderCombo->addItem(tr("硬件编码（帧率稳定，启动较慢）"),
                            static_cast<int>(port::HydrocapEncoderPreference::Hardware));
    m_encoderCombo->setToolTip(
        tr("自动：30fps 常规录屏优先使用软件编码器（启动较快），60fps 优先使用硬件编码器。\n"
           "软件/硬件：显式指定；若所选类别中没有可用编码器，将报告错误，不会静默切换类别。"));

    // 点击高亮：勾选才出现光圈，半径与时长只有勾上才可调（关着调了也不生效，摆着只会误导）。
    m_clickHighlightCheck = new QCheckBox(tr("点击时显示光圈"), paramsBox);
    m_clickHighlightCheck->hide();
    m_clickHighlightCheck->setObjectName(QStringLiteral("clickHighlightCheck"));
    m_clickHighlightCheck->setToolTip(tr("光圈的尺寸与持续时间可调整，并会一并录入视频"));
    m_clickRadiusSpin = new QSpinBox(paramsBox);
    m_clickRadiusSpin->setObjectName(QStringLiteral("clickRadiusSpin"));
    m_clickRadiusSpin->setRange(2, 400);
    m_clickRadiusSpin->setValue(HydrocapRecordingSettings{}.clickHighlightRadius);
    m_clickRadiusSpin->setSuffix(tr(" px"));
    m_clickRadiusSpin->setMinimumWidth(100);
    m_clickRadiusSpin->setToolTip(tr("光圈外圈半径（像素）"));
    m_clickRadiusSpin->setEnabled(false);
    m_clickDurationSpin = new QSpinBox(paramsBox);
    m_clickDurationSpin->setObjectName(QStringLiteral("clickDurationSpin"));
    m_clickDurationSpin->setRange(50, 5000);
    m_clickDurationSpin->setSingleStep(50);
    m_clickDurationSpin->setValue(500);
    m_clickDurationSpin->setSuffix(tr(" ms"));
    m_clickDurationSpin->setMinimumWidth(110);
    m_clickDurationSpin->setToolTip(tr("光圈从出现到完全消失的时间"));
    m_clickDurationSpin->setEnabled(false);
    m_clickColor = HydrocapRecordingSettings{}.clickHighlightColor;
    m_clickColorButton = new HydrocapFlatButton(paramsBox);
    m_clickColorButton->setObjectName(QStringLiteral("clickColorButton"));
    m_clickColorButton->setFixedSize(44, 22);
    m_clickColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
    m_clickColorButton->setEnabled(false);
    connect(m_clickColorButton, &QPushButton::clicked, this, [this] {
        const QColor picked = pickColor(m_clickColor, this, tr("选择光圈颜色"));
        if (!picked.isValid()) {
            return;
        }
        m_clickColor = picked;
        schedulePreviewRefresh();
        applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
        // 改颜色是"立刻看得见"的偏好，不等用户再点保存：面板上没有保存按钮，
        // 不落盘的话下次开窗又回到白色。
        (void)persistSettings();
    });
    m_clickShadowColor = HydrocapRecordingSettings{}.clickHighlightShadowColor;
    m_clickShadowColorButton = new HydrocapFlatButton(paramsBox);
    m_clickShadowColorButton->setObjectName(QStringLiteral("clickShadowColorButton"));
    m_clickShadowColorButton->setFixedSize(44, 22);
    m_clickShadowColorButton->setCursor(Qt::PointingHandCursor);
    applyColorSwatch(m_clickShadowColorButton, tr("光圈阴影色"), m_clickShadowColor);
    m_clickShadowColorButton->setEnabled(false);
    m_clickShadowColorButton->setToolTip(
        tr("光圈背后的衬底色：当光圈与背景颜色相近时用于增强对比"));
    connect(m_clickShadowColorButton, &QPushButton::clicked, this, [this] {
        const QColor picked = pickColor(m_clickShadowColor, this, tr("选择光圈阴影颜色"));
        if (!picked.isValid()) {
            return;
        }
        m_clickShadowColor = picked;
        schedulePreviewRefresh();
        applyColorSwatch(m_clickShadowColorButton, tr("光圈阴影色"), m_clickShadowColor);
        (void)persistSettings();
    });
    auto* clickRadiusLabel = new QLabel(tr("半径"), paramsBox);
    auto* clickDurationLabel = new QLabel(tr("时长"), paramsBox);
    auto* clickRow = new QHBoxLayout();
    clickRow->addWidget(clickRadiusLabel);
    clickRow->addWidget(m_clickRadiusSpin);
    clickRow->addWidget(clickDurationLabel);
    clickRow->addWidget(m_clickDurationSpin);
    clickRow->addWidget(new QLabel(tr("颜色"), paramsBox));
    clickRow->addWidget(m_clickColorButton);
    clickRow->addWidget(m_clickShadowColorButton);
    clickRow->addStretch(1);
    m_clickRow = clickRow;

    m_countdownCombo = new HydrocapComboBox(paramsBox);
    m_countdownCombo->setObjectName(QStringLiteral("countdownCombo"));
    m_countdownCombo->setMinimumWidth(220);
    for (const int seconds : {0, 3, 5, 10}) {
        m_countdownCombo->addItem(seconds == 0 ? tr("立即开始") : tr("%1 秒").arg(seconds), seconds);
    }

    m_containerCombo = new HydrocapComboBox(paramsBox);
    m_containerCombo->setObjectName(QStringLiteral("containerCombo"));
    m_containerCombo->setMinimumWidth(220);
    // 条目从容器能力表生成，不在界面代码里另写一份清单：加一种格式只改表一处。
    // 显示名用大写（MP4/MKV…），data 里存容器名。
    for (const config::HydrocapContainerProfile* const* item = config::allContainers();
         *item != nullptr; ++item) {
        const QString name = QString::fromUtf8((*item)->name);
        m_containerCombo->addItem(name.toUpper(), name);
    }

    m_templateEdit = new QLineEdit(paramsBox);
    m_templateEdit->setObjectName(QStringLiteral("templateEdit"));
    m_templateEdit->setText(defaultNameTemplate());
    m_templateEdit->setMinimumWidth(260);
    m_templateEdit->setToolTip(tr("可用占位符：{date} 日期、{time} 时间"));

    m_directoryEdit = new QLineEdit(paramsBox);
    m_directoryEdit->setObjectName(QStringLiteral("directoryEdit"));
    m_directoryEdit->setMinimumWidth(260);
    m_directoryEdit->setPlaceholderText(tr("录制文件的存放目录"));
    m_browseButton = new HydrocapFlatButton(tr("浏览…"), paramsBox);
    m_browseButton->setObjectName(QStringLiteral("browseButton"));
    auto* directoryRow = new QHBoxLayout();
    directoryRow->addWidget(m_directoryEdit, 1);
    directoryRow->addWidget(m_browseButton);
    m_directoryRow = directoryRow;

    form->addRow(tr("帧率"), m_fpsCombo);
    form->addRow(tr("画质"), m_qualityCombo);
    form->addRow(tr("码率"), m_bitrateSpin);
    form->addRow(tr("音源"), m_audioModeCombo);
    form->addRow(tr("设备"), m_audioDeviceCombo);
    form->addRow(tr("系统声音设备"), m_audioDevice2Combo);
    form->addRow(tr("增益"), volumeRow);
    form->addRow(tr("采集方式"), m_backendCombo);
    form->addRow(tr("编码方式"), m_encoderCombo);
    form->addRow(tr("光圈"), clickRow);
    form->addRow(tr("倒计时"), m_countdownCombo);
    form->addRow(tr("视频格式"), m_containerCombo);
    form->addRow(tr("文件名"), m_templateEdit);
    form->addRow(tr("保存到"), directoryRow);

    m_paramsScroll = new QScrollArea(central);
    m_paramsScroll->setObjectName(QStringLiteral("paramsScroll"));
    m_paramsScroll->setWidgetResizable(true);
    m_paramsScroll->setFrameShape(QFrame::NoFrame);
    m_paramsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_paramsScroll->setWidget(paramsBox);
    root->insertWidget(1, m_paramsScroll, 1);

    m_sourcesDock = new QDockWidget(tr("录制源"), this);
    m_sourcesDock->setObjectName(QStringLiteral("sourcesDock"));
    auto* sourcesHost = new QWidget(m_sourcesDock);
    auto* sourcesLayout = new QVBoxLayout(sourcesHost);
    sourcesLayout->setContentsMargins(0, 0, 0, 0);
    m_sourcesDock->setWidget(sourcesHost);
    addDockWidget(Qt::LeftDockWidgetArea, m_sourcesDock);

    m_sourcesDock->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea
                                  | Qt::BottomDockWidgetArea);
    m_sourcesDock->hide();
    auto* sourceList = new SourceList(sourcesHost);
    sourceList->rowMoveRequested = [this](int from, int to) { moveSourceRow(from, to); };
    m_sourcesList = sourceList;
    class SourceRowDelegate final : public QStyledItemDelegate {
    public:
        using QStyledItemDelegate::QStyledItemDelegate;
    protected:
        void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override
        {
            QStyledItemDelegate::initStyleOption(option, index);
            option->text.clear();
        }
    };
    m_sourcesList->setItemDelegate(new SourceRowDelegate(m_sourcesList));
    m_sourcesList->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_sourcesList, &QListWidget::customContextMenuRequested, this, [this](const QPoint& point) {
        auto* item = m_sourcesList->itemAt(point);
        if (!item) {
            return;
        }
        const auto kind = static_cast<SourceKind>(item->data(Qt::UserRole).toInt());
        const auto index = item->data(Qt::UserRole + 1);
        const QPoint global = m_sourcesList->viewport()->mapToGlobal(point);
        if (item->isSelected() && m_sourcesList->selectedItems().size() > 1) {
            QMenu menu(this);
            menu.addAction(tr("批量编辑"), this, &HydrocapMainWindow::editSelectedSource);
            auto* remove = menu.addAction(tr("移除所选录制源"), this, &HydrocapMainWindow::removeSelectedSource);
            remove->setEnabled(m_removeSourceButton->isEnabled());
            menu.exec(global);
            return;
        }
        if (index.isValid()) {
            showPreviewLayerMenu(index.toLongLong(), global);
        } else if (kind == SourceKind::Screen || kind == SourceKind::Camera || kind == SourceKind::Drawing) {
            showPreviewSourceMenu(kind, global);
        }
    });
    m_sourcesList->setObjectName(QStringLiteral("sourcesList"));
    sourcesLayout->addWidget(m_sourcesList, 1);

    auto* sourceActions = new QHBoxLayout();
    auto* add = new HydrocapFlatButton(tr("添加录制源"), sourcesHost);
    add->setObjectName(QStringLiteral("addSourceButton"));
    auto* menu = new QMenu(add);
    for (const auto& entry : {
             std::pair{tr("屏幕采集"), SourceKind::Screen},
             std::pair{tr("麦克风"), SourceKind::Microphone},
             std::pair{tr("系统声音"), SourceKind::SystemAudio},
             std::pair{tr("摄像头"), SourceKind::Camera},
             std::pair{tr("鼠标指针"), SourceKind::Cursor},
             std::pair{tr("点击光圈"), SourceKind::Click},
             std::pair{tr("文字"), SourceKind::Text},
             std::pair{tr("图片贴纸"), SourceKind::Image},
             std::pair{tr("自由绘图"), SourceKind::Drawing}}) {
        menu->addAction(entry.first, this, [this, kind = entry.second] { addSource(kind); });
    }
    add->setMenu(menu);
    sourceActions->addWidget(add);
    auto* edit = new HydrocapFlatButton(tr("编辑"), sourcesHost);
    edit->setObjectName(QStringLiteral("editSourceButton"));
    sourceActions->addWidget(edit);
    m_removeSourceButton = new HydrocapFlatButton(tr("移除"), sourcesHost);
    m_removeSourceButton->setObjectName(QStringLiteral("removeSourceButton"));
    sourceActions->addWidget(m_removeSourceButton);
    sourcesLayout->addLayout(sourceActions);
    connect(m_removeSourceButton, &QPushButton::clicked, this,
            &HydrocapMainWindow::removeSelectedSource);
    connect(edit, &QPushButton::clicked, this, &HydrocapMainWindow::editSelectedSource);
    connect(m_sourcesList, &QListWidget::itemDoubleClicked, this,
            &HydrocapMainWindow::editSelectedSource);
    m_editSourceButton = edit;
    connect(m_sourcesList, &QListWidget::itemSelectionChanged, this, [this] {
        updateSourceActions();
        syncPreviewLayers();
        const auto* item = selectedSourceItem();
        if (m_previewDrawingEditing
            && (!item
                || item->data(Qt::UserRole).toInt() != static_cast<int>(SourceKind::Drawing))) {
            setPreviewDrawingEditing(false);
            savePreviewLayers();
        }
    });


    // ── 状态区：灯 + 文案 + 计时 ──────────────────────────────
    auto* statusRow = new QHBoxLayout();
    statusRow->setSpacing(10);

    m_stateDot = new QLabel(central);
    m_stateDot->setObjectName(QStringLiteral("stateDot"));
    m_stateDot->setFixedSize(14, 14);
    m_stateText = new QLabel(central);
    m_stateText->setObjectName(QStringLiteral("stateText"));
    QFont stateFont = m_stateText->font();
    stateFont.setPointSize(stateFont.pointSize() + 2);
    stateFont.setBold(true);
    m_stateText->setFont(stateFont);

    m_elapsedLabel = new QLabel(QStringLiteral("00:00:00"), central);
    m_elapsedLabel->setObjectName(QStringLiteral("elapsedLabel"));
    QFont elapsedFont = m_elapsedLabel->font();
    elapsedFont.setFamily(QStringLiteral("Consolas"));
    elapsedFont.setStyleHint(QFont::Monospace);
    elapsedFont.setPointSize(26);
    elapsedFont.setBold(true);
    m_elapsedLabel->setFont(elapsedFont);

    statusRow->addWidget(m_stateDot);
    statusRow->addWidget(m_stateText);
    statusRow->addStretch(1);
    statusRow->addWidget(m_elapsedLabel);
    root->addLayout(statusRow);

    m_metricsLabel = new QLabel(central);
    m_metricsLabel->setObjectName(QStringLiteral("metricsLabel"));
    m_metricsLabel->setAlignment(Qt::AlignRight | Qt::AlignTop);
    setMetricsText(QString());

    m_hintLabel = new QLabel(central);
    m_hintLabel->setObjectName(QStringLiteral("hintLabel"));
    m_hintLabel->setWordWrap(true);
    m_hintLabel->setTextFormat(Qt::PlainText);
    m_hintLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_hintLabel->setAlignment(Qt::AlignLeft | Qt::AlignTop);

    auto* recordingInfoRow = new QHBoxLayout();
    recordingInfoRow->addWidget(m_hintLabel, 1);
    recordingInfoRow->addWidget(m_metricsLabel);
    root->addLayout(recordingInfoRow);

    // ── 按钮行 ────────────────────────────────────────────────
    constexpr int actionButtonSize = 38;
    constexpr int actionButtonSpacing = 8;
    auto* buttonBar = new QWidget(central);
    buttonBar->setFixedHeight(actionButtonSize * 2);
    auto* buttonRow = new QGridLayout(buttonBar);
    buttonRow->setContentsMargins(0, 0, 0, 0);
    buttonRow->setHorizontalSpacing(actionButtonSpacing);
    m_startButton = new RecordingButton(central);
    m_startButton->setObjectName(QStringLiteral("startButton"));
    m_startButton->setDefault(true);
    m_startButton->setFixedSize(actionButtonSize * 2, actionButtonSize * 2);
    setPrimaryStopMode(false);
    m_pauseButton = new HydrocapIconButton(central);
    m_pauseButton->setObjectName(QStringLiteral("pauseButton"));
    m_pauseButton->setIcon(icon(HydrocapIcon::Pause));
    auto pauseSizePolicy = m_pauseButton->sizePolicy();
    pauseSizePolicy.setRetainSizeWhenHidden(true);
    m_pauseButton->setSizePolicy(pauseSizePolicy);
    m_pauseButton->hide();
    m_screenshotButton = new HydrocapIconButton(central);
    m_screenshotButton->setObjectName(QStringLiteral("screenshotButton"));
    m_screenshotButton->setIcon(icon(HydrocapIcon::Camera));
    m_screenshotButton->setToolTip(tr("快速截图（直接保存）"));
    m_openFolderButton = new HydrocapIconButton(central);
    m_openFolderButton->setObjectName(QStringLiteral("openFolderButton"));
    m_openFolderButton->setIcon(icon(HydrocapIcon::Folder));
    m_openFolderButton->setToolTip(tr("打开文件保存目录"));
    m_recordingListButton = new HydrocapIconButton(central);
    m_recordingListButton->setObjectName(QStringLiteral("recordingListButton"));
    m_recordingListButton->setIcon(icon(HydrocapIcon::ListVideo));
    m_recordingListButton->setToolTip(tr("查看并回放已录制的文件"));

    m_editorButton = new HydrocapIconButton(central);
    m_editorButton->setObjectName(QStringLiteral("editorButton"));
    m_editorButton->setIcon(icon(HydrocapIcon::Scissors));
    m_editorButton->setToolTip(tr("打开独立剪辑窗口"));
    connect(m_editorButton, &QPushButton::clicked, this, &HydrocapMainWindow::openEditor);

    for (auto* button : {m_pauseButton, m_screenshotButton,
                         m_recordingListButton, m_editorButton, m_openFolderButton}) {
        button->setFixedSize(actionButtonSize, actionButtonSize);
        button->setIconSize(QSize(20, 20));
        button->setAccessibleName(button->toolTip());
    }

    auto* libraryButtons = new QHBoxLayout();
    libraryButtons->setSpacing(actionButtonSpacing);
    libraryButtons->addWidget(m_recordingListButton);
    libraryButtons->addWidget(m_editorButton);
    libraryButtons->addStretch();
    const int sideWidth = actionButtonSize * 2 + actionButtonSpacing;
    buttonRow->setColumnMinimumWidth(0, sideWidth);
    buttonRow->setColumnMinimumWidth(4, sideWidth);
    buttonRow->setColumnStretch(0, 1);
    buttonRow->setColumnStretch(4, 1);
    buttonRow->addLayout(libraryButtons, 0, 0);
    buttonRow->addWidget(m_pauseButton, 0, 1, Qt::AlignVCenter);
    buttonRow->addWidget(m_startButton, 0, 2, Qt::AlignCenter);
    buttonRow->addWidget(m_screenshotButton, 0, 3, Qt::AlignVCenter);
    buttonRow->addWidget(m_openFolderButton, 0, 4, Qt::AlignRight | Qt::AlignVCenter);
    root->addWidget(buttonBar);

    setCentralWidget(central);

    // 预览自动刷新做防抖：切目标/改分辨率时连续几个信号只抓一帧。
    m_previewRefreshTimer = new QTimer(this);
    m_previewRefreshTimer->setTimerType(Qt::PreciseTimer);
    m_previewRefreshTimer->setInterval(kPreviewIntervalMs);
    connect(m_previewRefreshTimer, &QTimer::timeout, this, &HydrocapMainWindow::refreshPreview);
    m_previewWatcher = new QFutureWatcher<HydrocapGrabbedFrame>(this);
    connect(m_previewWatcher, &QFutureWatcher<HydrocapGrabbedFrame>::finished, this, [this] {
        m_previewInFlight = false;
        if (m_advancedMode && isVisible() && m_previewVisible
            && m_previewJobRevision == m_previewRevision) {
            const auto grabbed = m_previewWatcher->result();
            if (!grabbed.image.isNull()) {
                m_previewLabel->setToolTip(QString());
                m_previewLabel->setFrame(grabbed.image, m_previewJobSourceSize,
                                         m_previewJobShowsRecording);
                syncPreviewDrawingGeometry();
            } else {
                m_previewLabel->showFrameStatus(tr("等待采集画面"));
                m_previewLabel->setToolTip(grabbed.error.toHtmlEscaped());
            }
        }
        if (m_previewTap) {
            presentLatestPreviewFrame(false);
        }
    });

    // 倒计时浮层是独立的置顶工具窗口。**不能给它主窗口当父窗口**：Windows 会把有
    // owner 的 tool window 跟着 owner 一起最小化，用户点最小化时倒计时也跟着消失。
    // 生命周期由析构函数手动管理（见 ~HydrocapMainWindow）。
    m_countdownOverlay = new HydrocapCountdownOverlay(nullptr);

    // 录制区域提示框同样是独立的置顶工具窗口，不挂主窗口为父，避免被最小化时一起带走。
    m_regionFrameOverlay = new HydrocapRegionFrameOverlay(nullptr);
}

HydrocapSourceLayerVisual HydrocapMainWindow::sourceVisual(const SourceLayer& layer) const
{
    HydrocapSourceLayerVisual visual{layer.image, layer.position, layer.scale, layer.rotation,
        !layer.hidden, false, layer.kind == SourceKind::Text ? layer.value : QString(),
        layer.fontFamily, layer.textColor, layer.bold, layer.textBackground};
    visual.appearance = layer.appearance;
    if (layer.kind == SourceKind::Drawing) {
        const auto index = &layer - m_sourceLayers.constData();
        if (!layer.hidden && index != m_drawingEditLayer) {
            QStringList serialized;
            for (const auto& entry : sourceLayerConfig(layer).value(QStringLiteral("strokes")).toArray()) {
                serialized.append(entry.toString());
            }
            const auto strokes = decodeDrawing(serialized);
            const QSize canvas = m_previewLabel->frameRect().size().expandedTo(QSize(640, 360));
            const QRect bounds = annotationDirtyRect(strokes, canvas);
            if (!bounds.isEmpty()) {
                visual.image = QImage(bounds.size(), QImage::Format_ARGB32_Premultiplied);
                visual.image.fill(Qt::transparent);
                QPainter painter(&visual.image);
                painter.translate(-bounds.topLeft());
                paintAnnotationStrokes(painter, canvas, strokes);
                visual.canvasPlacement = QRectF(qreal(bounds.x()) / canvas.width(),
                    qreal(bounds.y()) / canvas.height(), qreal(bounds.width()) / canvas.width(),
                    qreal(bounds.height()) / canvas.height());
            }
        }
    } else if (layer.kind == SourceKind::Screen) {
        visual.sharedCapture = screenSourceMatchesInput(layer);
        const auto layout = sourceLayerConfig(layer).value(QStringLiteral("canvas")).toArray();
        if (layout.size() == 4) {
            visual.canvasPlacement = QRectF(layout[0].toDouble(), layout[1].toDouble(),
                                            layout[2].toDouble(), layout[3].toDouble());
        }
    }
    return visual;
}

QList<HydrocapSourceLayerVisual> HydrocapMainWindow::sourceLayerVisuals() const
{
    QList<HydrocapSourceLayerVisual> layers;
    for (const auto& spec : sourceSpecs()) {
        if (spec.layer < 0 || spec.layer >= m_sourceLayers.size()) {
            continue;
        }
        const auto& layer = m_sourceLayers[spec.layer];
        if (sourceIsLayerKind(layer.kind) || layer.kind == SourceKind::Drawing) {
            layers.append(sourceVisual(layer));
        }
    }
    return layers;
}

void HydrocapMainWindow::syncPreviewLayers()
{
    const auto* item = selectedSourceItem();
    const QVariant layerId = item ? item->data(Qt::UserRole + 1) : QVariant();
    const qsizetype index = layerId.isValid() ? layerId.toLongLong() : -1;
    const auto source = selectedPreviewSource();
    const bool locked = !item || sourceLocked(source, index);
    auto group = selectedSources();
    group.removeIf([this](const auto& source) {
        return sourceLocked(source.first, source.second) || sourceHidden(source.first, source.second)
            || (source.second < 0 && source.first != SourceKind::Screen
                && source.first != SourceKind::Camera && source.first != SourceKind::Drawing);
    });
    QList<qsizetype> ids;
    QList<qsizetype> zOrder;
    for (const auto& spec : sourceSpecs()) {
        if (spec.layer >= 0) {
            if (spec.layer >= m_sourceLayers.size()) {
                continue;
            }
            const auto& layer = m_sourceLayers[spec.layer];
            if (sourceIsLayerKind(layer.kind) || layer.kind == SourceKind::Drawing) {
                ids.append(spec.layer);
                zOrder.append(spec.layer);
            } else if (layer.kind == SourceKind::Camera && !layer.hidden) {
                zOrder.append(spec.layer);
            }
        } else if (spec.kind == SourceKind::Camera) {
            zOrder.append(-1);
        } else if (spec.kind == SourceKind::Drawing) {
            zOrder.append(-2);
        } else if (spec.kind == SourceKind::Screen) {
            zOrder.append(-3);
        }
    }
    m_previewLabel->setLayers(sourceLayerVisuals(), ids, zOrder, locked ? -1 : index, source, locked,
                              group);
}

bool HydrocapMainWindow::sourceHidden(SourceKind kind, qsizetype layer) const
{
    if (layer < 0 && kind == SourceKind::Screen && !m_screenSourceEnabled) {
        return true;
    }
    return layer >= 0 && layer < m_sourceLayers.size() ? m_sourceLayers[layer].hidden
        : (m_hiddenSources & (quint32{1} << static_cast<int>(kind))) != 0;
}

bool HydrocapMainWindow::sourceLocked(SourceKind kind, qsizetype layer) const
{
    return layer >= 0 && layer < m_sourceLayers.size() ? m_sourceLayers[layer].locked
        : (m_lockedSources & (quint32{1} << static_cast<int>(kind))) != 0;
}

bool HydrocapMainWindow::sourceKindHidden(SourceKind kind) const
{
    if (!sourceHidden(kind)) {
        return false;
    }
    for (const auto& layer : m_sourceLayers) {
        if (layer.kind == kind && !layer.hidden) {
            return false;
        }
    }
    return true;
}

QString HydrocapMainWindow::sourceKindKey(SourceKind kind) const
{
    switch (kind) {
    case SourceKind::Screen: return QStringLiteral("screen");
    case SourceKind::Microphone: return QStringLiteral("microphone");
    case SourceKind::SystemAudio: return QStringLiteral("system_audio");
    case SourceKind::Camera: return QStringLiteral("camera");
    case SourceKind::Cursor: return QStringLiteral("cursor");
    case SourceKind::Click: return QStringLiteral("click");
    case SourceKind::Text: return QStringLiteral("text");
    case SourceKind::Image: return QStringLiteral("image");
    case SourceKind::Drawing: return QStringLiteral("drawing");
    }
    return {};
}

HydrocapMainWindow::SourceKind HydrocapMainWindow::sourceKindFromKey(const QString& key, bool* ok) const
{
    if (ok) {
        *ok = true;
    }
    if (key == QStringLiteral("screen")) return SourceKind::Screen;
    if (key == QStringLiteral("microphone")) return SourceKind::Microphone;
    if (key == QStringLiteral("system_audio")) return SourceKind::SystemAudio;
    if (key == QStringLiteral("camera")) return SourceKind::Camera;
    if (key == QStringLiteral("cursor")) return SourceKind::Cursor;
    if (key == QStringLiteral("click")) return SourceKind::Click;
    if (key == QStringLiteral("text")) return SourceKind::Text;
    if (key == QStringLiteral("image")) return SourceKind::Image;
    if (key == QStringLiteral("drawing")) return SourceKind::Drawing;
    if (ok) {
        *ok = false;
    }
    return SourceKind::Screen;
}

QString HydrocapMainWindow::sourceDefaultName(SourceKind kind) const
{
    switch (kind) {
    case SourceKind::Screen: return tr("屏幕采集");
    case SourceKind::Microphone: return tr("麦克风");
    case SourceKind::SystemAudio: return tr("系统声音");
    case SourceKind::Camera: return tr("摄像头");
    case SourceKind::Cursor: return tr("鼠标指针");
    case SourceKind::Click: return tr("点击光圈");
    case SourceKind::Text: return tr("文字");
    case SourceKind::Image: return tr("图片贴纸");
    case SourceKind::Drawing: return tr("自由绘图");
    }
    return {};
}

bool HydrocapMainWindow::sourceIsLayerKind(SourceKind kind) const
{
    return kind == SourceKind::Screen || kind == SourceKind::Text || kind == SourceKind::Image;
}

bool HydrocapMainWindow::sourceBaseEnabled(SourceKind kind) const
{
    switch (kind) {
    case SourceKind::Screen:
        return m_screenSourceEnabled;
    case SourceKind::Microphone:
    case SourceKind::SystemAudio: {
        const auto audio = m_audioModeCombo
            ? static_cast<HydrocapAudioMode>(m_audioModeCombo->currentData().toInt())
            : HydrocapAudioMode::None;
        if (kind == SourceKind::Microphone) {
            return audio == HydrocapAudioMode::Microphone || audio == HydrocapAudioMode::Mix;
        }
        return audio == HydrocapAudioMode::System || audio == HydrocapAudioMode::Mix;
    }
    case SourceKind::Camera:
        return m_cameraEnabled;
    case SourceKind::Cursor:
        return m_cursorCheck && m_cursorCheck->isChecked();
    case SourceKind::Click:
        return m_clickHighlightCheck && m_clickHighlightCheck->isChecked();
    case SourceKind::Drawing:
        return m_previewDrawingEnabled;
    case SourceKind::Text:
    case SourceKind::Image:
        return false;
    }
    return false;
}

QList<HydrocapMainWindow::SourceSpec> HydrocapMainWindow::sourceSpecs() const
{
    QList<SourceSpec> specs;
    for (const auto& spec : m_sourceOrder) {
        if (spec.layer >= 0) {
            if (spec.layer < m_sourceLayers.size() && m_sourceLayers[spec.layer].kind == spec.kind) {
                specs.append(spec);
            }
        } else if (spec.kind != SourceKind::Text && spec.kind != SourceKind::Image
                   && sourceBaseEnabled(spec.kind)) {
            specs.append(spec);
        }
    }
    return specs;
}

QStringList HydrocapMainWindow::sourceOrderTokens() const
{
    QStringList tokens;
    tokens.reserve(m_sourceOrder.size());
    for (const auto& spec : m_sourceOrder) {
        if (spec.layer < 0) {
            if (spec.kind == SourceKind::Text || spec.kind == SourceKind::Image
                || !sourceBaseEnabled(spec.kind)) {
                continue;
            }
            tokens << QStringLiteral("base:%1").arg(sourceKindKey(spec.kind));
            continue;
        }
        if (spec.layer >= m_sourceLayers.size() || m_sourceLayers[spec.layer].kind != spec.kind) {
            continue;
        }
        qsizetype occurrence = 0;
        for (qsizetype index = 0; index < spec.layer; ++index) {
            if (m_sourceLayers[index].kind == spec.kind) {
                ++occurrence;
            }
        }
        tokens << QStringLiteral("layer:%1:%2").arg(sourceKindKey(spec.kind)).arg(occurrence);
    }
    return tokens;
}

void HydrocapMainWindow::loadSourceOrder(const QStringList& tokens)
{
    m_sourceOrder.clear();
    for (const QString& token : tokens) {
        const QStringList parts = token.split(':');
        if (parts.size() == 2 && parts[0] == QStringLiteral("base")) {
            bool ok = false;
            const auto kind = sourceKindFromKey(parts[1], &ok);
            if (ok && kind != SourceKind::Text && kind != SourceKind::Image) {
                m_sourceOrder.append({kind, -1});
            }
        } else if (parts.size() == 3 && parts[0] == QStringLiteral("layer")) {
            bool ok = false;
            bool occurrenceOk = false;
            const auto kind = sourceKindFromKey(parts[1], &ok);
            const int occurrence = parts[2].toInt(&occurrenceOk);
            if (!ok || !occurrenceOk || occurrence < 0) {
                continue;
            }
            int seen = 0;
            for (qsizetype index = 0; index < m_sourceLayers.size(); ++index) {
                if (m_sourceLayers[index].kind != kind) {
                    continue;
                }
                if (seen == occurrence) {
                    m_sourceOrder.append({kind, index});
                    break;
                }
                ++seen;
            }
        }
    }
}

QJsonObject HydrocapMainWindow::screenTarget(const config::HydrocapVideoTrackConfig& video)
{
    return {{QStringLiteral("mode"), video.regionEnabled ? QStringLiteral("region")
                : video.windowId.empty() ? QStringLiteral("monitor") : QStringLiteral("window")},
            {QStringLiteral("monitor"), QString::fromStdString(video.deviceId)},
            {QStringLiteral("window"), QString::fromStdString(video.windowId)},
            {QStringLiteral("x"), video.regionX}, {QStringLiteral("y"), video.regionY},
            {QStringLiteral("width"), video.regionWidth}, {QStringLiteral("height"), video.regionHeight}};
}

void HydrocapMainWindow::applyScreenTarget(config::HydrocapVideoTrackConfig& video,
                                            const QJsonObject& target)
{
    const auto mode = target.value(QStringLiteral("mode")).toString();
    video.deviceId.clear();
    video.windowId.clear();
    video.regionEnabled = mode == QStringLiteral("region");
    video.regionX = target.value(QStringLiteral("x")).toInt();
    video.regionY = target.value(QStringLiteral("y")).toInt();
    video.regionWidth = target.value(QStringLiteral("width")).toInt();
    video.regionHeight = target.value(QStringLiteral("height")).toInt();
    if (mode == QStringLiteral("window")) {
        video.windowId = target.value(QStringLiteral("window")).toString().toStdString();
    } else if (!video.regionEnabled) {
        video.deviceId = target.value(QStringLiteral("monitor")).toString().toStdString();
    }
}

bool HydrocapMainWindow::screenSourceMatchesInput(const SourceLayer& layer) const
{
    const auto* input = screenInputLayer();
    if (input == &layer) {
        return true;
    }
    auto active = effectiveRecordingSettings().toConfig().video;
    auto other = active;
    applySourceInputEffects(active, input);
    applySourceInputEffects(other, &layer);
    if (active.drawCursor != other.drawCursor || active.cursorEffects != other.cursorEffects
        || active.clickHighlight != other.clickHighlight || active.extraClickHighlights != other.extraClickHighlights) {
        return false;
    }
    if (layer.value.isEmpty()) {
        return true;
    }
    auto target = sourceLayerConfig(layer);
    const auto current = screenTarget(currentVideoTrack());
    const auto mode = target.value(QStringLiteral("mode"));
    if (mode != current.value(QStringLiteral("mode"))) {
        return false;
    }
    if (mode == QStringLiteral("region")) {
        for (const auto& key : {"x", "y", "width", "height"}) {
            const auto name = QString::fromLatin1(key);
            if (target.value(name) != current.value(name)) {
                return false;
            }
        }
        return true;
    }
    const auto key = mode == QStringLiteral("window") ? QStringLiteral("window") : QStringLiteral("monitor");
    return target.value(key) == current.value(key);
}

void HydrocapMainWindow::migrateScreenSource()
{
    if (!(m_advancedMode || m_inheritFullSources)) {
        return;
    }
    auto target = screenTarget(effectiveRecordingSettings().toConfig().video);
    for (auto& layer : m_sourceLayers) {
        if (layer.kind == SourceKind::Screen && layer.value.isEmpty()) {
            layer.value = QString::fromUtf8(QJsonDocument(target).toJson(QJsonDocument::Compact));
        }
    }
    if (!m_screenSourceEnabled) {
        migrateInputEffectBindings();
        return;
    }
    target.insert(QStringLiteral("canvas"), QJsonArray{m_screenPlacement.x(), m_screenPlacement.y(),
        m_screenPlacement.width(), m_screenPlacement.height()});
    SourceLayer layer{};
    layer.kind = SourceKind::Screen;
    layer.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    layer.name = tr("屏幕采集");
    layer.value = QString::fromUtf8(QJsonDocument(target).toJson(QJsonDocument::Compact));
    layer.hidden = sourceHidden(SourceKind::Screen);
    layer.locked = sourceLocked(SourceKind::Screen);
    auto specs = sourceSpecs();
    const auto index = m_sourceLayers.size();
    m_sourceLayers.append(std::move(layer));
    auto old = std::find_if(specs.begin(), specs.end(), [](const SourceSpec& spec) {
        return spec.kind == SourceKind::Screen && spec.layer < 0;
    });
    if (old != specs.end()) {
        old->layer = index;
    } else {
        specs.prepend({SourceKind::Screen, index});
    }
    m_sourceOrder = std::move(specs);
    m_screenSourceEnabled = false;
    m_previewLabel->setScreenVisible(false);
    migrateInputEffectBindings();
}

void HydrocapMainWindow::migrateInputEffectBindings()
{
    const auto* screen = screenInputLayer();
    const QJsonValue target = screen ? QJsonValue(screen->id) : QJsonValue(QJsonValue::Null);
    for (auto& layer : m_sourceLayers) {
        if (layer.kind != SourceKind::Cursor && layer.kind != SourceKind::Click) {
            continue;
        }
        auto config = sourceLayerConfig(layer);
        const auto saved = config.value(QStringLiteral("screenSource"));
        if (saved.isUndefined() || (saved.isString() && saved.toString().isEmpty())) {
            config.insert(QStringLiteral("screenSource"), target);
            layer.value = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
        }
    }
}

void HydrocapMainWindow::refreshScreenSources(bool enabled)
{
    if (!enabled) {
        stopScreenSources();
        return;
    }
    if (m_screenSourcesDirty && m_runtime.sources) {
        auto old = std::exchange(m_screenSources, {});
        QJsonArray effects;
        for (const auto& effect : m_sourceLayers) {
            if ((effect.kind == SourceKind::Click || effect.kind == SourceKind::Cursor) && !effect.hidden) {
                effects.append(effect.value);
            }
        }
        const auto effectKey = QString::fromUtf8(QJsonDocument(effects).toJson(QJsonDocument::Compact));
        for (qsizetype i = 0; i < m_sourceLayers.size(); ++i) {
            const auto& layer = m_sourceLayers[i];
            if (layer.kind != SourceKind::Screen || layer.hidden || screenSourceMatchesInput(layer)) {
                continue;
            }
            const auto key = layer.id + layer.value + effectKey;
            const auto existing = std::find_if(old.begin(), old.end(), [&](const auto& entry) {
                return entry.first == i && entry.second && entry.second->configuration == key;
            });
            if (existing != old.end()) {
                m_screenSources.emplace_back(i, std::move(existing->second));
                continue;
            }
            const auto target = sourceLayerConfig(layer);
            auto config = effectiveRecordingSettings().toConfig().video;
            config.format.width = config.format.height = 0;
            config.format.frameRate = {kPreviewFrameRate, 1};
            applyScreenTarget(config, target);
            applySourceInputEffects(config, &layer);
            auto feed = std::make_shared<ScreenSourceFeed>(key);
            auto source = m_runtime.sources->createVideoSource(config);
            if (source.ok()) {
                feed->source = std::move(source).value();
            }
            if (!feed->source || !feed->source->start(*feed).ok()) {
                setHint(tr("无法打开屏幕采集来源：%1").arg(layer.name));
            }
            m_screenSources.emplace_back(i, std::move(feed));
        }
        for (const auto& [index, feed] : old) {
            if (feed && feed->source) {
                (void)feed->source->stop();
            }
        }
        m_screenSourcesDirty = false;
    }
    QHash<qsizetype, QImage> images;
    for (const auto& [index, feed] : m_screenSources) {
        images.insert(index, feed->latest());
    }
    m_previewLabel->setScreenFrames(std::move(images));
}

void HydrocapMainWindow::stopScreenSources()
{
    for (const auto& [index, feed] : m_screenSources) {
        if (feed->source) {
            (void)feed->source->stop();
        }
    }
    m_screenSources.clear();
    m_screenSourcesDirty = true;
    if (m_previewLabel) {
        m_previewLabel->setScreenFrames({});
    }
}

void HydrocapMainWindow::reconcileSourceOrder()
{
    const auto contains = [](const QList<SourceSpec>& specs, SourceSpec spec) {
        return std::any_of(specs.begin(), specs.end(), [spec](const SourceSpec& entry) {
            return entry.kind == spec.kind && entry.layer == spec.layer;
        });
    };
    QList<SourceSpec> order;
    for (const auto& spec : m_sourceOrder) {
        const bool valid = spec.layer >= 0
            ? (spec.layer < m_sourceLayers.size() && m_sourceLayers[spec.layer].kind == spec.kind)
            : (spec.kind != SourceKind::Text && spec.kind != SourceKind::Image
               && sourceBaseEnabled(spec.kind));
        if (valid && !contains(order, spec)) {
            order.append(spec);
        }
    }
    if (m_sourceOrder.isEmpty()) {
        const QList<SourceKind> baseOrder{SourceKind::Screen, SourceKind::Microphone,
                                          SourceKind::SystemAudio, SourceKind::Camera,
                                          SourceKind::Cursor, SourceKind::Click};
        for (const auto kind : baseOrder) {
            if (sourceBaseEnabled(kind)) {
                order.append({kind, -1});
            }
        }
        for (qsizetype index = 0; index < m_sourceLayers.size(); ++index) {
            order.append({m_sourceLayers[index].kind, index});
        }
        if (sourceBaseEnabled(SourceKind::Drawing)) {
            order.append({SourceKind::Drawing, -1});
        }
        m_sourceOrder = order;
        return;
    }
    const auto beforeDrawing = [&order]() -> qsizetype {
        for (qsizetype index = 0; index < order.size(); ++index) {
            if (order[index].layer < 0 && order[index].kind == SourceKind::Drawing) {
                return index;
            }
        }
        return order.size();
    };
    for (const auto kind : {SourceKind::Screen, SourceKind::Microphone, SourceKind::SystemAudio,
                            SourceKind::Camera, SourceKind::Cursor, SourceKind::Click}) {
        if (sourceBaseEnabled(kind) && !contains(order, {kind, -1})) {
            order.insert(beforeDrawing(), {kind, -1});
        }
    }
    for (qsizetype index = 0; index < m_sourceLayers.size(); ++index) {
        const SourceSpec spec{m_sourceLayers[index].kind, index};
        if (contains(order, spec)) {
            continue;
        }
        int position = -1;
        for (int token = 0; token < order.size(); ++token) {
            if (order[token].layer >= 0) {
                position = token + 1;
            }
        }
        order.insert(position < 0 ? beforeDrawing() : position, spec);
    }
    if (sourceBaseEnabled(SourceKind::Drawing)
        && !contains(order, {SourceKind::Drawing, -1})) {
        order.append({SourceKind::Drawing, -1});
    }
    m_sourceOrder = order;
}

void HydrocapMainWindow::selectSourceSpec(const SourceSpec& spec)
{
    for (int row = 0; row < m_sourcesList->count(); ++row) {
        auto* item = m_sourcesList->item(row);
        const QVariant layer = item->data(Qt::UserRole + 1);
        const qsizetype index = layer.isValid() ? layer.toLongLong() : -1;
        if (static_cast<SourceKind>(item->data(Qt::UserRole).toInt()) == spec.kind
            && index == spec.layer) {
            m_sourcesList->setCurrentItem(item, QItemSelectionModel::ClearAndSelect);
            return;
        }
    }
}

void HydrocapMainWindow::moveSourceRow(int from, int to)
{
    QList<SourceSpec> refs;
    for (int row = 0; row < m_sourcesList->count(); ++row) {
        const auto* item = m_sourcesList->item(row);
        const QVariant layer = item->data(Qt::UserRole + 1);
        refs.append({static_cast<SourceKind>(item->data(Qt::UserRole).toInt()),
                     layer.isValid() ? layer.toLongLong() : -1});
    }
    if (from < 0 || from >= refs.size()) {
        return;
    }
    const SourceSpec moved = refs.at(from);
    refs.removeAt(from);
    if (to > from) {
        --to;
    }
    to = std::clamp(to, 0, static_cast<int>(refs.size()));
    refs.insert(to, moved);
    m_sourceOrder = refs;
    reconcileSourceOrder();
    refreshSourceList();
    selectSourceSpec(moved);
    savePreviewLayers();
}

QJsonObject HydrocapMainWindow::sourceLayerConfig(const SourceLayer& layer) const
{
    const QJsonDocument document = QJsonDocument::fromJson(layer.value.toUtf8());
    return document.isObject() ? document.object() : QJsonObject{};
}

HydrocapMainWindow::SourceLayer HydrocapMainWindow::makeExtraSource(SourceKind kind) const
{
    SourceLayer layer{};
    layer.kind = kind;
    qsizetype count = 0;
    for (const auto& entry : m_sourceLayers) {
        if (entry.kind == kind) {
            ++count;
        }
    }
    layer.name = count == 0 ? sourceDefaultName(kind)
        : tr("%1 %2").arg(sourceDefaultName(kind)).arg(count + 1);
    QJsonObject config;
    switch (kind) {
    case SourceKind::Microphone:
    case SourceKind::SystemAudio: {
        const auto audio = static_cast<HydrocapAudioMode>(m_audioModeCombo->currentData().toInt());
        QString deviceId;
        if (kind == SourceKind::SystemAudio) {
            if (audio == HydrocapAudioMode::System) {
                deviceId = m_audioDeviceCombo->currentData().toString();
            } else if (audio == HydrocapAudioMode::Mix) {
                deviceId = m_audioDevice2Combo->currentData().toString();
            }
        } else if (audio == HydrocapAudioMode::Microphone || audio == HydrocapAudioMode::Mix) {
            deviceId = m_audioDeviceCombo->currentData().toString();
        }
        config.insert(QStringLiteral("deviceId"), deviceId);
        config.insert(QStringLiteral("volume"), 1.0);
        break;
    }
    case SourceKind::Camera: {
        config.insert(QStringLiteral("deviceId"), m_cameraDeviceId);
        const auto cameraCount = std::count_if(m_sourceLayers.cbegin(), m_sourceLayers.cend(),
            [](const SourceLayer& layer) { return layer.kind == SourceKind::Camera; });
        const auto corner = (static_cast<int>(m_cameraOptions.corner) + cameraCount) % 4;
        config.insert(QStringLiteral("corner"), static_cast<int>(corner));
        config.insert(QStringLiteral("scale"), m_cameraOptions.scale);
        config.insert(QStringLiteral("margin"), m_cameraOptions.margin);
        config.insert(QStringLiteral("mirror"), m_cameraOptions.mirror);
        break;
    }
    case SourceKind::Click:
        config.insert(QStringLiteral("radius"), m_clickRadiusSpin->value());
        config.insert(QStringLiteral("width"), 0);
        config.insert(QStringLiteral("durationMs"), m_clickDurationSpin->value());
        config.insert(QStringLiteral("color"), m_clickColor.name(QColor::HexRgb));
        config.insert(QStringLiteral("shadow"), m_clickShadowColor.name(QColor::HexRgb));
        break;
    case SourceKind::Drawing:
        config.insert(QStringLiteral("strokes"), QJsonArray());
        break;
    case SourceKind::Cursor:
    case SourceKind::Screen:
    case SourceKind::Text:
    case SourceKind::Image:
        break;
    }
    layer.value = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
    return layer;
}

void HydrocapMainWindow::editExtraSource(qsizetype layerIndex)
{
    if (layerIndex < 0 || layerIndex >= m_sourceLayers.size()) {
        return;
    }
    auto& layer = m_sourceLayers[layerIndex];
    if (layer.locked) {
        return;
    }
    const SourceKind kind = layer.kind;
    if (kind == SourceKind::Drawing) {
        if (layer.drawingLocked) {
            setHint(tr("此绘图来源的笔画已锁定。请在来源右键菜单中解锁。"));
            return;
        }
        ensurePreviewDrawing();
        if (m_previewDrawingEditing) {
            setPreviewDrawingEditing(false);
        }
        m_savedPrimaryDrawing = encodeDrawing(m_previewDrawing->snapshot());
        QStringList strokes;
        for (const auto& value : sourceLayerConfig(layer).value(QStringLiteral("strokes")).toArray()) {
            strokes.append(value.toString());
        }
        auto decoded = decodeDrawing(strokes);
        if (layer.position || layer.scale != 1.0 || layer.rotation != 0.0) {
            const auto frame = m_previewLabel->frameRect();
            const auto bounds = m_previewLabel->layerRect(layerIndex);
            const auto original = sourceVisual(layer).canvasPlacement;
            if (!frame.isEmpty() && !bounds.isEmpty() && original) {
                const auto toPixels = QTransform::fromScale(frame.width(), frame.height());
                const auto from = toPixels.map(original->center());
                const auto to = QRectF(bounds).center() - frame.topLeft();
                QTransform transform;
                transform.translate(to.x(), to.y()).rotate(layer.rotation)
                    .scale(layer.scale, layer.scale).translate(-from.x(), -from.y());
                const auto normalized = toPixels * transform * toPixels.inverted();
                for (auto& stroke : decoded) {
                    transformAnnotationStroke(stroke, normalized, layer.scale, layer.rotation != 0.0);
                }
                layer.position.reset();
                layer.scale = 1.0;
                layer.rotation = 0.0;
            }
        }
        m_previewDrawing->replaceStrokes(std::move(decoded));
        m_drawingEditLayer = layerIndex;
        syncPreviewLayers();
        m_previewDrawingEditing = false;
        setPreviewDrawingEditing(true);
        return;
    }

    QJsonObject config = sourceLayerConfig(layer);
    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("extraSourceEditor"));
    dialog.setWindowTitle(tr("编辑%1").arg(layer.name));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout();
    auto* nameEdit = new QLineEdit(layer.name, &dialog);
    nameEdit->setObjectName(QStringLiteral("sourceNameEdit"));
    form->addRow(tr("名称"), nameEdit);
    QComboBox* deviceCombo = nullptr;
    QDoubleSpinBox* volumeSpin = nullptr;
    QCheckBox* muted = nullptr;
    SourceAudioMeter meter;
    std::unique_ptr<port::IHydrocapAudioSource> meterSource;
    QTimer meterTimer;
    QSpinBox* radiusSpin = nullptr;
    QSpinBox* widthSpin = nullptr;
    QSpinBox* durationSpin = nullptr;
    QCheckBox* mirrorCheck = nullptr;
    QComboBox* effectScreen = nullptr;
    QSpinBox* offsetX = nullptr;
    QSpinBox* offsetY = nullptr;
    QComboBox* cursorStyle = nullptr;
    QDoubleSpinBox* cursorScale = nullptr;
    std::array<QCheckBox*, 3> clickButtons{};
    QColor rightColor(config.value(QStringLiteral("rightColor")).toString());
    QColor middleColor(config.value(QStringLiteral("middleColor")).toString());
    QComboBox* cameraFormat = nullptr;
    auto cameraAppearance = loadAppearance(config.value(QStringLiteral("captureAppearance")).toObject());
    QColor color = m_clickColor;
    QColor shadow = m_clickShadowColor;
    HydrocapFlatButton* colorButton = nullptr;
    HydrocapFlatButton* shadowButton = nullptr;
    const auto addDeviceCombo = [&] {
        deviceCombo = new HydrocapComboBox(&dialog);
        deviceCombo->setObjectName(QStringLiteral("extraSourceDeviceCombo"));
        const bool camera = kind == SourceKind::Camera;
        if (camera) {
            deviceCombo->addItem(tr("系统默认摄像头"), QString());
            for (const QCameraDevice& device : QMediaDevices::videoInputs()) {
                deviceCombo->addItem(device.description(), QString::fromUtf8(device.id()));
            }
        } else {
            const bool loopback = kind == SourceKind::SystemAudio;
            deviceCombo->addItem(loopback ? tr("默认系统输出") : tr("默认麦克风"), QString());
            for (const auto& device : m_audioDevices) {
                if (device.isLoopback == loopback) {
                    deviceCombo->addItem(QString::fromStdString(device.displayName),
                                         QString::fromStdString(device.id));
                }
            }
            if (loopback) {
                for (const auto& window : enumerateWindowCandidates()) {
                    DWORD pid = 0;
                    GetWindowThreadProcessId(reinterpret_cast<HWND>(window.handle), &pid);
                    const auto id = QStringLiteral("app:%1").arg(pid);
                    if (pid == 0 || pid == GetCurrentProcessId() || deviceCombo->findData(id) >= 0) {
                        continue;
                    }
                    const auto path = audioProcessPath(pid);
                    if (!path.isEmpty()) {
                        deviceCombo->addItem(tr("应用 · %1 (%2)").arg(window.title, QFileInfo(path).fileName()), id);
                        deviceCombo->setItemData(deviceCombo->count() - 1, path, Qt::UserRole + 1);
                    }
                }
            }
        }
        const QString current = config.value(QStringLiteral("deviceId")).toString();
        int index = deviceCombo->findData(current);
        if (index < 0 && !current.isEmpty()) {
            deviceCombo->addItem(current.startsWith(QStringLiteral("app:"))
                    ? tr("应用已退出，请重新选择") : current, current);
            index = deviceCombo->count() - 1;
            deviceCombo->setItemData(index, config.value(QStringLiteral("processPath")).toString(),
                                     Qt::UserRole + 1);
        }
        if (index >= 0) {
            deviceCombo->setCurrentIndex(index);
        }
        form->addRow(camera ? tr("摄像头") : tr("设备"), deviceCombo);
    };
    const auto addEffectTarget = [&] {
        effectScreen = new HydrocapComboBox(&dialog);
        effectScreen->setObjectName(QStringLiteral("effectScreenSourceCombo"));
        effectScreen->addItem(tr("未绑定（不显示）"), QString());
        for (int row = 0; row < m_sourcesList->count(); ++row) {
            const auto* item = m_sourcesList->item(row);
            const QVariant index = item->data(Qt::UserRole + 1);
            if (item->data(Qt::UserRole).toInt() == static_cast<int>(SourceKind::Screen)
                && index.isValid()) {
                const auto& screen = m_sourceLayers[index.toLongLong()];
                effectScreen->addItem(item->text(), screen.id);
                effectScreen->setItemData(effectScreen->count() - 1, item->toolTip(), Qt::ToolTipRole);
            }
        }
        const auto id = config.value(QStringLiteral("screenSource")).toString();
        int selected = effectScreen->findData(id);
        if (selected < 0 && !id.isEmpty()) {
            effectScreen->addItem(tr("屏幕来源已移除"), id);
            selected = effectScreen->count() - 1;
        }
        effectScreen->setCurrentIndex(std::max(0, selected));
        form->addRow(tr("绑定屏幕来源"), effectScreen);
        const auto addOffset = [&](const QString& title, const QString& key) {
            auto* offset = new QSpinBox(&dialog);
            offset->setRange(-4096, 4096);
            offset->setSuffix(tr(" 像素"));
            offset->setValue(config.value(key).toInt());
            form->addRow(title, offset);
            return offset;
        };
        offsetX = addOffset(tr("横向偏移"), QStringLiteral("offsetX"));
        offsetY = addOffset(tr("纵向偏移"), QStringLiteral("offsetY"));
    };
    switch (kind) {
    case SourceKind::Microphone:
    case SourceKind::SystemAudio: {
        addDeviceCombo();
        volumeSpin = new QDoubleSpinBox(&dialog);
        volumeSpin->setRange(0.0, 2.0);
        volumeSpin->setSingleStep(0.1);
        volumeSpin->setDecimals(2);
        volumeSpin->setValue(config.value(QStringLiteral("volume")).toDouble(1.0));
        form->addRow(tr("音量"), volumeSpin);
        muted = new QCheckBox(tr("静音"), &dialog);
        muted->setChecked(config.value(QStringLiteral("muted")).toBool());
        form->addRow(muted);
        auto* level = new QProgressBar(&dialog);
        level->setRange(0, 100);
        auto* testLevel = new QPushButton(tr("测试电平"), &dialog);
        testLevel->setEnabled(bool(m_runtime.sources));
        form->addRow(testLevel, level);
        const bool loopback = kind == SourceKind::SystemAudio;
        const auto stopMeter = [&, testLevel, level] {
            if (meterSource) {
                (void)meterSource->stop();
                meterSource.reset();
                meterTimer.stop();
                (void)meter.readPeak();
                level->setValue(0);
                testLevel->setText(tr("测试电平"));
            }
        };
        connect(deviceCombo, &QComboBox::currentIndexChanged, &dialog, stopMeter);
        connect(testLevel, &QPushButton::clicked, &dialog, [&, testLevel, loopback, stopMeter] {
            if (meterSource) {
                stopMeter();
                return;
            }
            config::HydrocapAudioTrackConfig track;
            track.loopback = loopback;
            applyAudioSelection(track, deviceCombo->currentData().toString(),
                                deviceCombo->currentData(Qt::UserRole + 1).toString());
            auto created = m_runtime.sources->createAudioSource(track);
            if (created.ok()) {
                meterSource = std::move(created).value();
            }
            if (!meterSource || !meterSource->start(meter).ok()) {
                meterSource.reset();
                showErrorNotice(&dialog, tr("无法测试电平"), tr("请检查设备或重新选择正在运行的应用。"));
                return;
            }
            testLevel->setText(tr("停止测试"));
            meterTimer.start(100);
        });
        connect(&meterTimer, &QTimer::timeout, &dialog, [&, level] {
            const auto peak = meter.readPeak();
            level->setValue(muted->isChecked() ? 0 : std::min(100, qRound(peak * volumeSpin->value())));
        });
        break;
    }
    case SourceKind::Camera: {
        addDeviceCombo();
        cameraFormat = new HydrocapComboBox(&dialog);
        const auto fillFormats = [&, cameraFormat] {
            const auto id = deviceCombo->currentData().toString();
            const auto selected = config.value(QStringLiteral("captureFormat")).toString();
            QCameraDevice device = QMediaDevices::defaultVideoInput();
            if (!id.isEmpty()) {
                device = QCameraDevice();
                const auto devices = QMediaDevices::videoInputs();
                for (const auto& candidate : devices) {
                    if (QString::fromUtf8(candidate.id()) == id) {
                        device = candidate;
                        break;
                    }
                }
            }
            cameraFormat->clear();
            cameraFormat->addItem(tr("自动"), QString());
            for (const auto& format : device.videoFormats()) {
                const auto size = format.resolution();
                const QString key = QStringLiteral("%1:%2:%3:%4").arg(size.width()).arg(size.height())
                    .arg(format.maxFrameRate(), 0, 'f', 3).arg(static_cast<int>(format.pixelFormat()));
                if (cameraFormat->findData(key) < 0) {
                    cameraFormat->addItem(tr("%1 × %2 · 最高 %3 fps · %4")
                        .arg(size.width()).arg(size.height()).arg(format.maxFrameRate(), 0, 'f', 1)
                        .arg(QVideoFrameFormat::pixelFormatToString(format.pixelFormat())), key);
                }
            }
            if (id == config.value(QStringLiteral("deviceId")).toString()
                && !selected.isEmpty() && cameraFormat->findData(selected) < 0) {
                cameraFormat->addItem(tr("上次选择的格式不可用"), selected);
            }
            cameraFormat->setCurrentIndex(std::max(0, cameraFormat->findData(selected)));
        };
        connect(deviceCombo, &QComboBox::currentIndexChanged, &dialog, fillFormats);
        fillFormats();
        form->addRow(tr("采集格式（同设备共用）"), cameraFormat);
        auto* actual = new QLabel(&dialog);
        form->addRow(tr("实际采集"), actual);
        const auto showActual = [&, actual] {
            for (const auto& camera : m_extraCameras) {
                if (camera.layer != layerIndex || !camera.overlay->captureSource()) {
                    continue;
                }
                const auto image = camera.overlay->latestPreviewImage();
                if (!image.isNull()) {
                    actual->setText(tr("%1 × %2 · %3 fps").arg(image.width()).arg(image.height())
                        .arg(camera.overlay->captureSource()->captureRate(), 0, 'f', 1));
                    return;
                }
            }
            actual->setText(tr("等待预览帧"));
        };
        connect(&meterTimer, &QTimer::timeout, &dialog, showActual);
        showActual();
        meterTimer.start(1000);
        const auto options = cameraSourceOptions(layer);
        const auto frame = m_previewLabel->frameRect();
        const auto preview = m_previewLabel->layerRect(layerIndex);
        const auto fallback = computeCameraRect(1280, 720, 1280, 720, options);
        const auto bounds = frame.isEmpty() || preview.isEmpty()
            ? QRectF(fallback.x / 1280.0, fallback.y / 720.0, fallback.width / 1280.0,
                     fallback.height / 720.0)
            : relativeRect(QRectF(preview), QRectF(frame));
        auto* x = placementPercent(*form, tr("横向位置（相对画布宽度）"),
            QStringLiteral("cameraLayerX"), options.hasCustomRect ? options.rectX : bounds.x(),
            -800, 800, &dialog);
        auto* y = placementPercent(*form, tr("纵向位置（相对画布高度）"),
            QStringLiteral("cameraLayerY"), options.hasCustomRect ? options.rectY : bounds.y(),
            -800, 800, &dialog);
        auto* width = placementPercent(*form, tr("宽度（保持比例）"),
            QStringLiteral("cameraLayerWidth"), options.hasCustomRect ? options.rectWidth : bounds.width(),
            5, 100, &dialog);
        const QPointF initial(x->value(), y->value());
        const double initialWidth = width->value();
        mirrorCheck = new QCheckBox(tr("左右镜像"), &dialog);
        mirrorCheck->setChecked(options.mirror);
        form->addRow(mirrorCheck);
        const auto updateCrop = addImageAppearanceFields(*form, dialog, cameraAppearance, false, false);
        connect(&dialog, &QDialog::accepted, &dialog, [&, x, y, width, mirrorCheck, initial, initialWidth] {
            if (QPointF(x->value(), y->value()) != initial || width->value() != initialWidth) {
                config.insert(QStringLiteral("custom"), true);
                config.insert(QStringLiteral("x"), x->value() / 100);
                config.insert(QStringLiteral("y"), y->value() / 100);
                config.insert(QStringLiteral("width"), width->value() / 100);
            }
            config.insert(QStringLiteral("mirror"), mirrorCheck->isChecked());
        });
        connect(&dialog, &QDialog::accepted, &dialog, updateCrop);
        break;
    }
    case SourceKind::Cursor:
        addEffectTarget();
        cursorStyle = new HydrocapComboBox(&dialog);
        cursorStyle->addItems({tr("系统样式"), tr("圆点"), tr("十字")});
        cursorStyle->setCurrentIndex(std::clamp(config.value(QStringLiteral("style")).toInt(), 0, 2));
        form->addRow(tr("样式"), cursorStyle);
        cursorScale = placementPercent(*form, tr("大小"), {}, config.value(QStringLiteral("scale")).toDouble(1),
                                        25, 400, &dialog);
        cursorScale->setToolTip(tr("自定义样式、大小或偏移时，绑定的屏幕来源使用 GDI 合成光标。"));
        break;
    case SourceKind::Click: {
        addEffectTarget();
        const int mask = config.value(QStringLiteral("buttonMask")).toInt(7);
        const std::array labels{tr("左键"), tr("右键"), tr("中键")};
        auto* buttonRow = new QHBoxLayout();
        for (std::size_t i = 0; i < labels.size(); ++i) {
            clickButtons[i] = new QCheckBox(labels[i], &dialog);
            clickButtons[i]->setChecked(mask & (1 << i));
            buttonRow->addWidget(clickButtons[i]);
        }
        form->addRow(tr("响应按键"), buttonRow);
        radiusSpin = new QSpinBox(&dialog);
        radiusSpin->setRange(1, 200);
        radiusSpin->setValue(config.value(QStringLiteral("radius")).toInt(36));
        form->addRow(tr("半径"), radiusSpin);
        widthSpin = new QSpinBox(&dialog);
        widthSpin->setRange(0, 60);
        widthSpin->setValue(config.value(QStringLiteral("width")).toInt(0));
        form->addRow(tr("环宽"), widthSpin);
        durationSpin = new QSpinBox(&dialog);
        durationSpin->setRange(50, 5000);
        durationSpin->setValue(config.value(QStringLiteral("durationMs")).toInt(500));
        form->addRow(tr("时长（毫秒）"), durationSpin);
        color = QColor(config.value(QStringLiteral("color")).toString());
        if (!color.isValid()) color = QColor(Qt::white);
        colorButton = new HydrocapFlatButton(&dialog);
        colorButton->setFixedSize(52, 24);
        applyColorSwatch(colorButton, tr("光圈颜色"), color);
        connect(colorButton, &QPushButton::clicked, &dialog, [&] {
            const QColor picked = pickColor(color, &dialog, tr("光圈颜色"));
            if (picked.isValid()) {
                color = picked;
                applyColorSwatch(colorButton, tr("光圈颜色"), color);
            }
        });
        form->addRow(tr("颜色"), colorButton);
        const auto addButtonColor = [&](const QString& label, QColor& value) {
            auto* button = new HydrocapFlatButton(&dialog);
            applyColorSwatch(button, label, value.isValid() ? value : color);
            connect(button, &QPushButton::clicked, &dialog, [&, button, label, selected = &value] {
                const auto picked = pickColor(selected->isValid() ? *selected : color, &dialog, label);
                if (picked.isValid()) {
                    *selected = picked;
                    applyColorSwatch(button, label, picked);
                }
            });
            form->addRow(label, button);
        };
        addButtonColor(tr("右键颜色"), rightColor);
        addButtonColor(tr("中键颜色"), middleColor);
        shadow = QColor(config.value(QStringLiteral("shadow")).toString());
        if (!shadow.isValid()) shadow = QColor(Qt::black);
        shadowButton = new HydrocapFlatButton(&dialog);
        shadowButton->setFixedSize(52, 24);
        applyColorSwatch(shadowButton, tr("阴影颜色"), shadow);
        connect(shadowButton, &QPushButton::clicked, &dialog, [&] {
            const QColor picked = pickColor(shadow, &dialog, tr("阴影颜色"));
            if (picked.isValid()) {
                shadow = picked;
                applyColorSwatch(shadowButton, tr("阴影颜色"), shadow);
            }
        });
        form->addRow(tr("阴影"), shadowButton);
        break;
    }
    default:
        break;
    }
    layout->addLayout(form);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    const auto result = dialog.exec();
    if (meterSource) {
        (void)meterSource->stop();
    }
    if (result != QDialog::Accepted) {
        return;
    }
    const QString name = nameEdit->text().trimmed();
    layer.name = name.isEmpty() ? sourceDefaultName(kind) : name;
    if (deviceCombo != nullptr) {
        config.insert(QStringLiteral("deviceId"), deviceCombo->currentData().toString());
        if (kind == SourceKind::SystemAudio) {
            config.insert(QStringLiteral("processPath"), deviceCombo->currentData(Qt::UserRole + 1).toString());
        }
    }
    if (cameraFormat) {
        const auto preference = cameraFormat->currentData().toString();
        config.insert(QStringLiteral("captureFormat"), preference);
        config.insert(QStringLiteral("captureAppearance"), saveAppearance(cameraAppearance));
        const auto deviceKey = [](const QString& id) {
            return id.isEmpty() ? QString::fromUtf8(QMediaDevices::defaultVideoInput().id()) : id;
        };
        const auto key = deviceKey(deviceCombo->currentData().toString());
        for (auto& other : m_sourceLayers) {
            if (&other == &layer || other.kind != SourceKind::Camera) {
                continue;
            }
            auto settings = sourceLayerConfig(other);
            if (deviceKey(settings.value(QStringLiteral("deviceId")).toString()) == key) {
                settings.insert(QStringLiteral("captureFormat"), preference);
                other.value = QString::fromUtf8(QJsonDocument(settings).toJson(QJsonDocument::Compact));
            }
        }
    }
    if (volumeSpin != nullptr) {
        config.insert(QStringLiteral("volume"), volumeSpin->value());
        config.insert(QStringLiteral("muted"), muted->isChecked());
    }
    if (effectScreen) {
        const auto id = effectScreen->currentData().toString();
        config.insert(QStringLiteral("screenSource"), id.isEmpty()
            ? QJsonValue(QJsonValue::Null) : QJsonValue(id));
        config.insert(QStringLiteral("offsetX"), offsetX->value());
        config.insert(QStringLiteral("offsetY"), offsetY->value());
    }
    if (cursorStyle) {
        config.insert(QStringLiteral("style"), cursorStyle->currentIndex());
        config.insert(QStringLiteral("scale"), cursorScale->value() / 100);
    }
    if (radiusSpin != nullptr) {
        config.insert(QStringLiteral("radius"), radiusSpin->value());
        config.insert(QStringLiteral("width"), widthSpin->value());
        config.insert(QStringLiteral("durationMs"), durationSpin->value());
        config.insert(QStringLiteral("color"), color.name(QColor::HexRgb));
        config.insert(QStringLiteral("shadow"), shadow.name(QColor::HexRgb));
        int mask = 0;
        for (std::size_t i = 0; i < clickButtons.size(); ++i) {
            if (clickButtons[i]->isChecked()) {
                mask |= 1 << i;
            }
        }
        config.insert(QStringLiteral("buttonMask"), mask);
        config.insert(QStringLiteral("rightColor"), rightColor.isValid() ? rightColor.name() : QString());
        config.insert(QStringLiteral("middleColor"), middleColor.isValid() ? middleColor.name() : QString());
    }
    layer.value = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
    if (kind == SourceKind::Click || kind == SourceKind::Cursor) {
        schedulePreviewRefresh();
    }
    refreshSourceList();
    savePreviewLayers();
}

QListWidgetItem* HydrocapMainWindow::selectedSourceItem() const
{
    const auto rows = m_sourcesList->selectedItems();
    return rows.size() == 1 ? rows.front() : nullptr;
}

QList<std::pair<HydrocapMainWindow::SourceKind, qsizetype>> HydrocapMainWindow::selectedSources() const
{
    QList<std::pair<SourceKind, qsizetype>> selected;
    for (const auto* row : m_sourcesList->selectedItems()) {
        const QVariant layer = row->data(Qt::UserRole + 1);
        selected.append({static_cast<SourceKind>(row->data(Qt::UserRole).toInt()),
                         layer.isValid() ? layer.toLongLong() : -1});
    }
    return selected;
}

void HydrocapMainWindow::updateSourceActions()
{
    const auto selected = selectedSources();
    bool editable = false;
    bool removable = false;
    for (const auto& [kind, layer] : selected) {
        if (!sourceLocked(kind, layer)) {
            editable = true;
            removable = true;
        }
    }
    m_editSourceButton->setEnabled(editable || selected.size() > 1);
    m_editSourceButton->setText(selected.size() > 1 ? tr("批量编辑") : tr("编辑"));
    m_removeSourceButton->setEnabled(removable);
}

void HydrocapMainWindow::setSourceState(SourceKind kind, qsizetype layer, bool lock, bool enabled, bool commit)
{
    if (enabled) {
        m_groupDrag.reset();
    }
    if (layer >= 0) {
        auto& entry = m_sourceLayers[layer];
        (lock ? entry.locked : entry.hidden) = enabled;
        if (m_dragLayer == layer && enabled) {
            m_dragLayer = -1;
            m_layerDragChanged = false;
        }
    } else {
        auto& mask = lock ? m_lockedSources : m_hiddenSources;
        const quint32 bit = quint32{1} << static_cast<int>(kind);
        mask = enabled ? mask | bit : mask & ~bit;
        if (kind == SourceKind::Drawing) {
            if (enabled) {
                setPreviewDrawingEditing(false);
            }
            m_previewLabel->setDrawing(sourceHidden(kind) ? nullptr : m_previewDrawing);
        } else if (kind == SourceKind::Camera && enabled) {
            if (!lock) {
                stopPreviewCamera();
            }
        }
    }
    if (!lock && kind == SourceKind::Camera) {
        m_previewCameraSourcesDirty = true;
    }
    if (!lock && kind == SourceKind::Screen) {
        schedulePreviewRefresh();
    }
    if (!lock && (kind == SourceKind::Cursor || kind == SourceKind::Click)) {
        schedulePreviewRefresh();
    }
    if (enabled && m_previewBoxDrag && m_previewBoxDrag->source == kind) {
        m_previewBoxDrag.reset();
    }
    m_previewLabel->setScreenVisible(!sourceHidden(SourceKind::Screen));
    m_previewLabel->unsetCursor();
    if (commit) {
        updateSourceActions();
        syncPreviewLayers();
        savePreviewLayers();
    }
}

void HydrocapMainWindow::refreshSourceList()
{
    m_previewCameraSourcesDirty = true;
    m_screenSourcesDirty = true;
    m_previewLabel->setScreenFrames({});
    const auto selected = selectedSources();
    const QSignalBlocker blocker(m_sourcesList);
    reconcileSourceOrder();
    m_sourcesList->clear();
    const auto append = [this](SourceKind kind, const QString& name, qsizetype index = -1) {
        auto* item = new QListWidgetItem(name, m_sourcesList);
        item->setData(Qt::UserRole, static_cast<int>(kind));
        if (index >= 0) {
            item->setData(Qt::UserRole + 1, index);
        }
        auto* row = new QWidget(m_sourcesList);
        auto* layout = new QHBoxLayout(row);
        layout->setContentsMargins(8, 0, 4, 0);
        layout->setSpacing(2);
        auto* label = new QLabel(name, row);
        label->setTextFormat(Qt::PlainText);
        label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        label->setToolTip(name);
        label->setAttribute(Qt::WA_TransparentForMouseEvents);
        layout->addWidget(label, 1);
        const auto toggle = [this, row, layout, kind, index](bool lock) {
            auto* button = new HydrocapIconToolButton(row);
            button->setObjectName(lock ? QStringLiteral("sourceLockButton")
                                       : QStringLiteral("sourceVisibilityButton"));
            button->setAutoRaise(true);
            button->setCheckable(true);
            button->setRowToggle(true);
            button->setIconSize(QSize(18, 18));
            button->setFixedSize(28, 28);
            const auto updateIcon = [this, button, lock](bool checked) {
                const auto glyph = lock ? (checked ? HydrocapIcon::Lock : HydrocapIcon::Unlock)
                                        : (checked ? HydrocapIcon::EyeOff : HydrocapIcon::EyeOpen);
                const auto action = lock ? (checked ? tr("解锁录制源") : tr("锁定录制源"))
                                         : (checked ? tr("显示录制源") : tr("隐藏录制源"));
                button->setIcon(icon(glyph, button->palette().color(QPalette::ButtonText)));
                button->setToolTip(action);
                button->setAccessibleName(action);
            };
            button->setChecked(lock ? sourceLocked(kind, index) : sourceHidden(kind, index));
            updateIcon(button->isChecked());
            connect(button, &QToolButton::clicked, this, [this, kind, index, lock, updateIcon](bool on) {
                updateIcon(on);
                setSourceState(kind, index, lock, on);
            });
            layout->addWidget(button);
        };
        toggle(false);
        toggle(true);
        item->setSizeHint(QSize(0, 32));
        m_sourcesList->setItemWidget(item, row);
    };
    for (const auto& spec : sourceSpecs()) {
        if (spec.layer < 0) {
            append(spec.kind, sourceDefaultName(spec.kind));
            continue;
        }
        if (spec.layer >= m_sourceLayers.size()) {
            continue;
        }
        const auto& layer = m_sourceLayers[spec.layer];
        append(layer.kind, layer.name, spec.layer);
        auto* item = m_sourcesList->item(m_sourcesList->count() - 1);
        if (layer.kind == SourceKind::Screen) {
            const auto target = sourceLayerConfig(layer);
            const auto mode = target.value(QStringLiteral("mode")).toString();
            if (mode == QStringLiteral("window")) {
                const auto handle = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(
                    target.value(QStringLiteral("window")).toString().toULongLong()));
                const auto title = QString::fromStdString(windowTitleOf(handle));
                item->setToolTip(!IsWindow(handle) ? tr("窗口已失效，请重新选择")
                                                     : title.isEmpty() ? tr("无标题窗口") : title);
            } else if (mode == QStringLiteral("region")) {
                item->setToolTip(tr("区域 (%1, %2)，%3 × %4")
                    .arg(target.value(QStringLiteral("x")).toInt()).arg(target.value(QStringLiteral("y")).toInt())
                    .arg(target.value(QStringLiteral("width")).toInt()).arg(target.value(QStringLiteral("height")).toInt()));
            } else {
                const auto id = target.value(QStringLiteral("monitor")).toString();
                const auto device = std::find_if(m_videoDevices.cbegin(), m_videoDevices.cend(),
                    [&](const auto& entry) { return QString::fromStdString(entry.id) == id; });
                item->setToolTip(id.isEmpty() ? tr("默认显示器") : device == m_videoDevices.cend()
                    ? tr("显示器已失效，请重新选择") : QString::fromStdString(device->displayName));
            }
        }
        if ((layer.kind == SourceKind::Text || layer.kind == SourceKind::Image)
            && layer.image.isNull()) {
            item->setToolTip(tr("无法读取图片。请编辑此来源并重新选择图片。"));
        }
    }
    for (int i = 0; i < m_sourcesList->count(); ++i) {
        auto* row = m_sourcesList->item(i);
        const QVariant index = row->data(Qt::UserRole + 1);
        const auto kind = static_cast<SourceKind>(row->data(Qt::UserRole).toInt());
        if (selected.contains({kind, index.isValid() ? index.toLongLong() : -1})) {
            if (!m_sourcesList->currentItem()) {
                m_sourcesList->setCurrentItem(row, QItemSelectionModel::NoUpdate);
            }
            row->setSelected(true);
        }
    }
    updateSourceActions();
    syncPreviewLayers();
}

void HydrocapMainWindow::addSource(SourceKind kind, qsizetype layerIndex)
{
    const QScopedValueRollback editingSources(m_editingSources, true);
    const bool editing = layerIndex >= 0;
    const qsizetype layersBefore = m_sourceLayers.size();
    const auto storeLayer = [this, layerIndex, editing](SourceLayer layer) {
        if (editing) {
            layer.position = m_sourceLayers[layerIndex].position;
            layer.scale = m_sourceLayers[layerIndex].scale;
            layer.rotation = m_sourceLayers[layerIndex].rotation;
            layer.hidden = m_sourceLayers[layerIndex].hidden;
            layer.locked = m_sourceLayers[layerIndex].locked;
            m_sourceLayers[layerIndex] = std::move(layer);
        } else {
            m_sourceLayers.append(std::move(layer));
        }
    };
    qsizetype extraLayer = -1;
    const auto addExtra = [&] {
        m_sourceLayers.append(makeExtraSource(kind));
        extraLayer = m_sourceLayers.size() - 1;
        if (kind == SourceKind::Cursor || kind == SourceKind::Click) {
            const auto* selected = selectedSourceItem();
            const auto selectedLayer = selected ? selected->data(Qt::UserRole + 1) : QVariant();
            const SourceLayer* screen = screenInputLayer();
            if (selectedLayer.isValid()) {
                const auto& source = m_sourceLayers.at(selectedLayer.toLongLong());
                if (source.kind == SourceKind::Screen) {
                    screen = &source;
                }
            }
            auto& effect = m_sourceLayers[extraLayer];
            auto config = sourceLayerConfig(effect);
            config.insert(QStringLiteral("screenSource"), screen ? QJsonValue(screen->id)
                                                                  : QJsonValue(QJsonValue::Null));
            effect.value = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
        }
    };
    switch (kind) {
    case SourceKind::Microphone:
    case SourceKind::SystemAudio:
    case SourceKind::Camera:
    case SourceKind::Click:
    case SourceKind::Cursor:
    case SourceKind::Drawing:
        addExtra();
        break;
    case SourceKind::Screen: {
        SourceLayer layer{};
        layer.kind = SourceKind::Screen;
        layer.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        layer.name = tr("屏幕采集");
        for (int suffix = 2; std::any_of(m_sourceLayers.cbegin(), m_sourceLayers.cend(),
                [&layer](const SourceLayer& source) { return source.kind == SourceKind::Screen
                    && source.name == layer.name; }); ++suffix) {
            layer.name = tr("屏幕采集 %1").arg(suffix);
        }
        auto target = screenTarget(currentVideoTrack());
        const auto count = std::count_if(m_sourceLayers.cbegin(), m_sourceLayers.cend(),
            [](const SourceLayer& source) { return source.kind == SourceKind::Screen; });
        if (count == 0) {
            target.insert(QStringLiteral("canvas"), QJsonArray{0, 0, 1, 1});
        } else {
            layer.position = QPointF(0.04, std::min(0.8, 0.04 + 0.22 * count));
        }
        layer.value = QString::fromUtf8(QJsonDocument(target).toJson(QJsonDocument::Compact));
        storeLayer(std::move(layer));
        break;
    }
    case SourceKind::Text: {
        SourceLayer layer = editing ? m_sourceLayers[layerIndex] : SourceLayer{};
        layer.kind = kind;
        QDialog dialog(this);
        dialog.setWindowTitle(editing ? tr("编辑文字") : tr("添加文字"));
        auto* layout = new QVBoxLayout(&dialog);
        auto* form = new QFormLayout();
        auto* text = new QPlainTextEdit(layer.value, &dialog);
        text->setObjectName(QStringLiteral("sourceTextEdit"));
        form->addRow(tr("文字"), text);
        auto* font = new QFontComboBox(&dialog);
        if (!layer.fontFamily.isEmpty()) {
            font->setCurrentFont(QFont(layer.fontFamily));
        }
        form->addRow(tr("字体"), font);
        auto* color = new HydrocapFlatButton(&dialog);
        color->setFixedSize(52, 24);
        applyColorSwatch(color, tr("文字颜色"), layer.textColor);
        connect(color, &QPushButton::clicked, &dialog, [&] {
            const QColor picked = pickColor(layer.textColor, &dialog, tr("文字颜色"));
            if (picked.isValid()) {
                layer.textColor = picked;
                applyColorSwatch(color, tr("文字颜色"), picked);
            }
        });
        form->addRow(tr("颜色"), color);
        auto* bold = new QCheckBox(tr("粗体"), &dialog);
        bold->setObjectName(QStringLiteral("sourceTextBold"));
        bold->setChecked(layer.bold);
        form->addRow(bold);
        auto* background = new QCheckBox(tr("显示文字背景"), &dialog);
        background->setChecked(layer.textBackground);
        form->addRow(background);
        auto* fontSize = new QSpinBox(&dialog);
        fontSize->setObjectName(QStringLiteral("sourceTextFontSize"));
        fontSize->setRange(8, 144);
        fontSize->setValue(layer.appearance.fontPixels);
        form->addRow(tr("字号"), fontSize);
        auto* alignment = new HydrocapComboBox(&dialog);
        alignment->addItems({tr("左对齐"), tr("居中"), tr("右对齐")});
        alignment->setCurrentIndex(layer.appearance.alignment == Qt::AlignHCenter ? 1
            : layer.appearance.alignment == Qt::AlignRight ? 2 : 0);
        form->addRow(tr("对齐"), alignment);
        auto* lineSpacing = placementPercent(*form, tr("行高"), {}, layer.appearance.lineHeight,
                                              75, 300, &dialog);
        auto* backgroundColor = new HydrocapFlatButton(&dialog);
        applyColorSwatch(backgroundColor, tr("背景颜色"), layer.appearance.backgroundColor);
        connect(backgroundColor, &QPushButton::clicked, &dialog, [&] {
            const auto picked = pickColor(layer.appearance.backgroundColor, &dialog, tr("背景颜色"));
            if (picked.isValid()) {
                layer.appearance.backgroundColor.setRgb(picked.red(), picked.green(), picked.blue(),
                                                        layer.appearance.backgroundColor.alpha());
                applyColorSwatch(backgroundColor, tr("背景颜色"), layer.appearance.backgroundColor);
            }
        });
        form->addRow(tr("背景颜色"), backgroundColor);
        auto* backgroundAlpha = placementPercent(*form, tr("背景不透明度"), {},
            layer.appearance.backgroundColor.alphaF(), 0, 100, &dialog);
        layout->addLayout(form);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        auto* ok = buttons->button(QDialogButtonBox::Ok);
        const auto updateOk = [text, ok] { ok->setEnabled(!text->toPlainText().trimmed().isEmpty()); };
        connect(text, &QPlainTextEdit::textChanged, &dialog, updateOk);
        updateOk();
        layout->addWidget(buttons);
        dialog.resize(520, 360);
        text->setFocus();
        if (dialog.exec() != QDialog::Accepted) {
            return;
        }
        layer.value = text->toPlainText().trimmed();
        layer.name = tr("文字 · %1").arg(layer.value.section('\n', 0, 0).left(32));
        layer.fontFamily = font->currentFont().family();
        layer.bold = bold->isChecked();
        layer.textBackground = background->isChecked();
        layer.appearance.fontPixels = fontSize->value();
        layer.appearance.alignment = alignment->currentIndex() == 1 ? Qt::AlignHCenter
            : alignment->currentIndex() == 2 ? Qt::AlignRight : Qt::AlignLeft;
        layer.appearance.lineHeight = lineSpacing->value() / 100;
        layer.appearance.backgroundColor.setAlphaF(backgroundAlpha->value() / 100);
        layer.image = renderSourceTextImage(layer.value, layer.fontFamily, layer.textColor, layer.bold,
            layer.textBackground, layer.appearance.fontPixels, layer.appearance.lineHeight);
        storeLayer(std::move(layer));
        break;
    }
    case SourceKind::Image: {
        SourceLayer layer = editing ? m_sourceLayers[layerIndex] : SourceLayer{};
        layer.kind = kind;
        QString path = layer.value;
        const auto choose = [&](QWidget* parent) {
            const QString selected = QFileDialog::getOpenFileName(parent, tr("选择图片贴纸"), path,
                tr("图片 (*.png *.jpg *.jpeg *.webp *.bmp)"));
            if (!selected.isEmpty()) {
                path = selected;
            }
        };
        if (editing) {
            QDialog dialog(this);
            dialog.setWindowTitle(tr("图片贴纸设置"));
            QFormLayout form(&dialog);
            QPushButton file(QFileInfo(path).fileName(), &dialog);
            form.addRow(tr("更换图片"), &file);
            connect(&file, &QPushButton::clicked, &dialog, [&] {
                choose(&dialog);
                file.setText(QFileInfo(path).fileName());
            });
            const auto readAppearance = addImageAppearanceFields(form, dialog, layer.appearance, true);
            QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
            form.addRow(&buttons);
            connect(&buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
            connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
            if (dialog.exec() != QDialog::Accepted) {
                return;
            }
            readAppearance();
        } else {
            choose(this);
        }
        if (path.isEmpty()) {
            return;
        }
        QImage image = loadSourceImage(path);
        if (image.isNull()) {
            showErrorNotice(this, tr("无法添加贴纸"), tr("无法读取所选图片。"));
            return;
        }
        layer.name = QFileInfo(path).fileName();
        layer.image = std::move(image);
        layer.value = path;
        storeLayer(std::move(layer));
        break;
    }
    }
    refreshSourceList();
    if (extraLayer >= 0) {
        for (int row = 0; row < m_sourcesList->count(); ++row) {
            const auto* item = m_sourcesList->item(row);
            if (item->data(Qt::UserRole + 1).isValid()
                && item->data(Qt::UserRole + 1).toLongLong() == extraLayer) {
                m_sourcesList->setCurrentRow(row, QItemSelectionModel::ClearAndSelect);
                break;
            }
        }
        if (kind == SourceKind::Drawing) {
            editExtraSource(extraLayer);
        } else if (kind == SourceKind::Click || kind == SourceKind::Cursor) {
            schedulePreviewRefresh();
        }
        savePreviewLayers();
        return;
    }
    if (kind == SourceKind::Text || kind == SourceKind::Image
        || (kind == SourceKind::Screen
            && (editing || m_sourceLayers.size() > layersBefore))) {
        selectPreviewLayer(editing ? layerIndex : m_sourceLayers.size() - 1);
    } else {
        for (int row = 0; row < m_sourcesList->count(); ++row) {
            const auto itemKind = static_cast<SourceKind>(
                m_sourcesList->item(row)->data(Qt::UserRole).toInt());
            if (itemKind == kind) {
                m_sourcesList->setCurrentRow(row, QItemSelectionModel::ClearAndSelect);
                break;
            }
        }
    }
    savePreviewLayers();
}

void HydrocapMainWindow::removeSelectedSource()
{
    auto selected = selectedSources();
    if (selected.isEmpty()) {
        return;
    }
    std::sort(selected.begin(), selected.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    m_sourcesList->clearSelection();
    for (const auto& [kind, layer] : selected) {
        if (!sourceLocked(kind, layer)) {
            removeSource(kind, layer);
        }
    }
    refreshSourceList();
    savePreviewLayers();
}

void HydrocapMainWindow::removeSource(SourceKind kind, qsizetype layer)
{
    if (layer >= 0) {
        if (layer < m_sourceLayers.size()) {
            if (m_previewBoxDrag && m_previewBoxDrag->layer >= 0) {
                m_previewBoxDrag.reset();
            }
            if (m_drawingEditLayer == layer) {
                setPreviewDrawingEditing(false);
            }
            m_sourceLayers.removeAt(layer);
            m_sourceOrder.removeIf([layer](const SourceSpec& source) { return source.layer == layer; });
            for (auto& source : m_sourceOrder) {
                if (source.layer > layer) {
                    --source.layer;
                }
            }
            if (m_drawingEditLayer > layer) {
                --m_drawingEditLayer;
            }
            if (kind == SourceKind::Click || kind == SourceKind::Cursor || kind == SourceKind::Screen) {
                schedulePreviewRefresh();
            }
        }
        return;
    }
    const auto audio = static_cast<HydrocapAudioMode>(m_audioModeCombo->currentData().toInt());
    const auto setAudio = [this](HydrocapAudioMode mode) {
        m_audioModeCombo->setCurrentIndex(m_audioModeCombo->findData(static_cast<int>(mode)));
    };
    switch (kind) {
    case SourceKind::Microphone:
        setAudio(audio == HydrocapAudioMode::Mix ? HydrocapAudioMode::System : HydrocapAudioMode::None);
        break;
    case SourceKind::SystemAudio:
        setAudio(audio == HydrocapAudioMode::Mix ? HydrocapAudioMode::Microphone : HydrocapAudioMode::None);
        break;
    case SourceKind::Camera:
        m_cameraEnabled = false;
        stopPreviewCamera();
        break;
    case SourceKind::Drawing:
        m_previewDrawingEnabled = false;
        setPreviewDrawingEditing(false);
        m_previewDrawing->reset();
        m_previewLabel->setDrawing(nullptr);
        break;
    case SourceKind::Cursor: m_cursorCheck->setChecked(false); break;
    case SourceKind::Click: m_clickHighlightCheck->setChecked(false); break;
    case SourceKind::Screen:
        m_screenSourceEnabled = false;
        m_previewLabel->setScreenVisible(false);
        break;
    case SourceKind::Text:
    case SourceKind::Image:
        break;
    }
}

void HydrocapMainWindow::editSelectedSource()
{
    const QScopedValueRollback editingSources(m_editingSources, true);
    const auto selected = selectedSources();
    if (selected.size() > 1) {
        QDialog dialog(this);
        dialog.setObjectName(QStringLiteral("batchSourceEditor"));
        dialog.setWindowTitle(tr("批量编辑来源"));
        auto* layout = new QVBoxLayout(&dialog);
        const auto makeCheck = [&](const QString& text, bool lock) {
            auto* check = new QCheckBox(text, &dialog);
            const auto count = std::count_if(selected.begin(), selected.end(), [&](const auto& source) {
                return lock ? sourceLocked(source.first, source.second)
                            : sourceHidden(source.first, source.second);
            });
            const bool mixed = count > 0 && count < selected.size();
            check->setTristate(mixed);
            check->setCheckState(mixed ? Qt::PartiallyChecked
                                     : count == 0 ? Qt::Unchecked : Qt::Checked);
            layout->addWidget(check);
            return check;
        };
        auto* hidden = makeCheck(tr("隐藏所选来源"), false);
        auto* locked = makeCheck(tr("锁定所选来源"), true);
        hidden->setObjectName(QStringLiteral("batchSourceHidden"));
        locked->setObjectName(QStringLiteral("batchSourceLocked"));
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        if (dialog.exec() == QDialog::Accepted) {
            for (const auto& [kind, layer] : selected) {
                if (hidden->checkState() != Qt::PartiallyChecked
                    && hidden->isChecked() != sourceHidden(kind, layer)) {
                    setSourceState(kind, layer, false, hidden->isChecked(), false);
                }
                if (locked->checkState() != Qt::PartiallyChecked
                    && locked->isChecked() != sourceLocked(kind, layer)) {
                    setSourceState(kind, layer, true, locked->isChecked(), false);
                }
            }
            refreshSourceList();
            savePreviewLayers();
        }
        return;
    }
    const auto* item = selectedSourceItem();
    if (item == nullptr) {
        return;
    }
    const auto kind = static_cast<SourceKind>(item->data(Qt::UserRole).toInt());
    const QVariant layer = item->data(Qt::UserRole + 1);
    const qsizetype layerIndex = layer.isValid() ? layer.toLongLong() : -1;
    if (sourceLocked(kind, layerIndex)) {
        return;
    }
    if (layerIndex >= 0 && !sourceIsLayerKind(kind)) {
        editExtraSource(layerIndex);
        return;
    }
    switch (kind) {
    case SourceKind::Drawing:
        setPreviewDrawingEditing(true);
        break;
    case SourceKind::Screen:
        if (layerIndex >= 0) {
            editScreenLayer(layerIndex);
        } else {
            editScreenSource();
        }
        break;
    case SourceKind::Text:
    case SourceKind::Image:
        addSource(kind, item->data(Qt::UserRole + 1).toLongLong());
        break;
    default:
        openSettingsPage(kind);
        break;
    }
}

void HydrocapMainWindow::editScreenLayer(qsizetype index)
{
    auto& layer = m_sourceLayers[index];
    auto target = sourceLayerConfig(layer);
    auto appearance = layer.appearance;
    QDialog dialog(this);
    dialog.setWindowTitle(tr("屏幕采集来源"));
    dialog.setObjectName(QStringLiteral("screenLayerTargetEditor"));
    auto* form = new QFormLayout(&dialog);
    auto* name = new QLineEdit(layer.name, &dialog);
    name->setObjectName(QStringLiteral("screenLayerName"));
    form->addRow(tr("名称"), name);
    auto* type = new HydrocapComboBox(&dialog);
    type->setObjectName(QStringLiteral("screenLayerTargetType"));
    type->addItem(tr("显示器"), QStringLiteral("monitor"));
    type->addItem(tr("窗口"), QStringLiteral("window"));
    type->addItem(tr("区域"), QStringLiteral("region"));
    type->setCurrentIndex(std::max(0, type->findData(target.value(QStringLiteral("mode")).toString())));
    auto* monitors = new HydrocapComboBox(&dialog);
    monitors->setObjectName(QStringLiteral("screenLayerMonitor"));
    monitors->addItem(tr("默认显示器"), QString());
    for (const auto& device : m_videoDevices) {
        monitors->addItem(QString::fromStdString(device.displayName), QString::fromStdString(device.id));
    }
    const auto savedMonitor = target.value(QStringLiteral("monitor")).toString();
    int monitorIndex = monitors->findData(savedMonitor);
    if (monitorIndex < 0 && !savedMonitor.isEmpty()) {
        monitors->addItem(tr("显示器已失效，请重新选择"), savedMonitor);
        monitorIndex = monitors->count() - 1;
    }
    monitors->setCurrentIndex(std::max(0, monitorIndex));
    auto* choose = new QPushButton(tr("选择目标…"), &dialog);
    choose->setObjectName(QStringLiteral("screenLayerChooseTarget"));
    auto* selected = new QLabel(&dialog);
    const auto selectedWindow = [&] {
        return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(
            target.value(QStringLiteral("window")).toString().toULongLong()));
    };
    const auto updateTarget = [&] {
        const auto mode = type->currentData().toString();
        monitors->setVisible(mode == QStringLiteral("monitor"));
        choose->setVisible(mode != QStringLiteral("monitor"));
        selected->setVisible(mode != QStringLiteral("monitor"));
        if (mode == QStringLiteral("region")) {
            const int width = target.value(QStringLiteral("width")).toInt();
            const int height = target.value(QStringLiteral("height")).toInt();
            selected->setText(width > 0 && height > 0
                ? tr("%1 × %2").arg(width).arg(height) : tr("请选择区域"));
        } else if (mode == QStringLiteral("window")) {
            const HWND window = selectedWindow();
            const QString title = QString::fromStdString(windowTitleOf(window));
            selected->setText(!IsWindow(window) ? tr("请选择窗口")
                : title.isEmpty() ? tr("无标题窗口") : title);
        }
    };
    connect(type, &QComboBox::currentIndexChanged, &dialog, updateTarget);
    connect(choose, &QPushButton::clicked, &dialog, [&] {
        if (type->currentData().toString() == QStringLiteral("window")) {
            dialog.hide();
            const auto window = pickCaptureWindow();
            dialog.show();
            if (window != 0) {
                target.insert(QStringLiteral("window"), QString::number(window));
            }
        } else {
            dialog.hide();
            const bool wasVisible = isVisible();
            if (wasVisible) {
                hide();
            }
            const QRect region = selectCaptureRegion(this);
            if (wasVisible) {
                show();
            }
            dialog.show();
            if (!region.isEmpty()) {
                target.insert(QStringLiteral("x"), region.x());
                target.insert(QStringLiteral("y"), region.y());
                target.insert(QStringLiteral("width"), region.width());
                target.insert(QStringLiteral("height"), region.height());
            }
        }
        updateTarget();
    });
    form->addRow(tr("采集类型"), type);
    form->addRow(monitors);
    form->addRow(choose, selected);
    const auto readAppearance = addImageAppearanceFields(*form, dialog, appearance, false);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const auto mode = type->currentData().toString();
        if ((mode == QStringLiteral("window") && !IsWindow(selectedWindow()))
            || (mode == QStringLiteral("region")
                && (target.value(QStringLiteral("width")).toInt() <= 0
                    || target.value(QStringLiteral("height")).toInt() <= 0))) {
            selected->setText(tr("请先选择目标"));
            return;
        }
        target.insert(QStringLiteral("mode"), mode);
        target.insert(QStringLiteral("monitor"), monitors->currentData().toString());
        dialog.accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    updateTarget();
    if (dialog.exec() == QDialog::Accepted) {
        readAppearance();
        layer.appearance = appearance;
        layer.value = QString::fromUtf8(QJsonDocument(target).toJson(QJsonDocument::Compact));
        if (!name->text().trimmed().isEmpty()) {
            layer.name = name->text().trimmed();
        }
        refreshSourceList();
        schedulePreviewRefresh();
        syncRegionFrame();
        savePreviewLayers();
    }
}

void HydrocapMainWindow::editScreenSource()
{
    if (m_advancedMode && sourceLocked(SourceKind::Screen)) {
        return;
    }
    constexpr int choose = QDialog::Accepted + 1;
    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("screenSourceEditor"));
    dialog.setWindowTitle(tr("屏幕采集设置"));
    auto* layout = new QVBoxLayout(&dialog);
    const auto original = collectSettings();
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.setMinimumSize(480, 280);
    dialog.resize(540, 320);
    int result;
    do {
        layout->insertWidget(0, m_paramsScroll, 1);
        m_paramsScroll->show();
        m_screenSourceEditor = &dialog;
        result = dialog.exec();
        m_screenSourceEditor = nullptr;
        layout->removeWidget(m_paramsScroll);
        m_paramsScroll->hide();
        m_paramsScroll->setParent(centralWidget());
        if (result == choose) {
            chooseTarget();
        }
    } while (result == choose);
    if (result != QDialog::Accepted) {
        const auto edited = collectSettings();
        if (edited.videoDeviceId != original.videoDeviceId || edited.windowId != original.windowId
            || edited.regionEnabled != original.regionEnabled || edited.region != original.region
            || edited.captureBackend != original.captureBackend
            || edited.regionFrameVisible != original.regionFrameVisible) {
            applySourceProfile(original);
        }
        return;
    }
    if (!persistSettings()) {
        showSaveFailure(tr("设置未能保存"));
    }
}

void HydrocapMainWindow::buildMenu()
{
    QMenu* fileMenu = menuBar()->addMenu(tr("文件"));
    auto* openAction = fileMenu->addAction(tr("打开录制…"), this,
                                           &HydrocapMainWindow::openRecordingFromDisk);
    openAction->setObjectName(QStringLiteral("openRecordingAction"));
    auto* historyAction = fileMenu->addAction(tr("录制历史"), this,
                                              &HydrocapMainWindow::showRecordingList);
    historyAction->setObjectName(QStringLiteral("recordingHistoryAction"));
    auto* editorAction = fileMenu->addAction(tr("剪辑…"), this, &HydrocapMainWindow::openEditor);
    editorAction->setObjectName(QStringLiteral("videoEditorAction"));
    fileMenu->addAction(tr("打开保存目录"), this, &HydrocapMainWindow::openOutputFolder);
    fileMenu->addSeparator();
    auto* settingsAction = fileMenu->addAction(tr("设置"), m_settingsButton, &QPushButton::click);
    settingsAction->setObjectName(QStringLiteral("openSettingsAction"));
    fileMenu->addSeparator();
    fileMenu->addAction(tr("退出"), this, &HydrocapMainWindow::quitApplication);

    auto* viewMenu = menuBar()->addMenu(tr("面板"));
    viewMenu->addAction(m_sourcesDock->toggleViewAction());

    QMenu* helpMenu = menuBar()->addMenu(tr("帮助"));
    helpMenu->addAction(tr("关于"), this, [this] {
        QMessageBox::about(this, tr("关于 hydrocap"),
                           tr("录制整个屏幕、指定窗口或选定区域。可在录制历史中播放和剪辑视频。"));
    });
}

void HydrocapMainWindow::buildTray()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        // 没有托盘也能用：录制期间窗口隐藏时，悬浮条仍然能停止与恢复窗口。
        return;
    }

    m_tray = new QSystemTrayIcon(makeRecordingIcon(QColor(0x9e, 0x9e, 0x9e)), this);
    m_tray->setToolTip(tr("hydrocap"));

    auto* menu = new QMenu(this);
    menu->addAction(tr("显示窗口"), this, &HydrocapMainWindow::restoreWindow);
    auto* trayEditor = menu->addAction(tr("剪辑…"), this, &HydrocapMainWindow::openEditor);
    trayEditor->setObjectName(QStringLiteral("trayVideoEditorAction"));
    menu->addSeparator();
    menu->addAction(tr("开始录制"), this, &HydrocapMainWindow::startRecording);
    menu->addAction(tr("停止录制"), this, &HydrocapMainWindow::stopRecording);
    menu->addSeparator();
    m_closePinsAction = menu->addAction(tr("关闭全部贴图"), this,
                                        &HydrocapMainWindow::closeAllScreenshotPins);
    m_closePinsAction->setObjectName(QStringLiteral("trayClosePinsAction"));
    m_closePinsAction->setEnabled(false);
    menu->addSeparator();
    menu->addAction(tr("退出"), this, &HydrocapMainWindow::quitApplication);
    m_tray->setContextMenu(menu);

    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::DoubleClick || reason == QSystemTrayIcon::Trigger) {
            restoreWindow();
        }
    });
    m_tray->show();
}

void HydrocapMainWindow::connectSignals()
{
    connect(m_startButton, &QPushButton::clicked, this,
            &HydrocapMainWindow::onPrimaryButtonClicked);
    connect(m_pauseButton, &QPushButton::clicked, this, &HydrocapMainWindow::togglePause);
    connect(m_screenshotButton, &QPushButton::clicked, this, &HydrocapMainWindow::takeScreenshot);
    connect(m_browseButton, &QPushButton::clicked, this, &HydrocapMainWindow::browseForDirectory);
    connect(m_openFolderButton, &QPushButton::clicked, this, &HydrocapMainWindow::openOutputFolder);
    connect(m_selectButton, &QPushButton::clicked, this, &HydrocapMainWindow::chooseTarget);
    connect(m_regionFrameCheck, &QCheckBox::toggled, this, [this](bool on) {
        m_regionFrameVisible = on;
        syncRegionFrame();
    });
    connect(m_clickHighlightCheck, &QCheckBox::toggled, this, [this](bool on) {
        // 关着的时候半径、时长与两个颜色都不可调：它们只对光圈有意义，能改却不起作用最容易
        // 让人误会（会以为自己已经设好了，录出来却没有）。
        m_clickRadiusSpin->setEnabled(on);
        m_clickDurationSpin->setEnabled(on);
        m_clickColorButton->setEnabled(on);
        m_clickShadowColorButton->setEnabled(on);
        if (m_quickCaptureBar) {
            if (auto* quickClick =
                    m_quickCaptureBar->findChild<QPushButton*>(QStringLiteral("quickClickHighlight"))) {
                const QSignalBlocker blocker(quickClick);
                quickClick->setChecked(on);
            }
        }
        schedulePreviewRefresh();
    });
    connect(m_clickRadiusSpin, &QSpinBox::editingFinished,
            this, &HydrocapMainWindow::schedulePreviewRefresh);
    connect(m_clickDurationSpin, &QSpinBox::editingFinished,
            this, &HydrocapMainWindow::schedulePreviewRefresh);
    connect(m_cursorCheck, &QCheckBox::toggled, this,
            &HydrocapMainWindow::schedulePreviewRefresh);
    connect(m_backendCombo, &QComboBox::currentIndexChanged, this,
            &HydrocapMainWindow::schedulePreviewRefresh);
    connect(m_refreshTargetsButton, &QPushButton::clicked, this, &HydrocapMainWindow::refreshDevices);
    connect(m_modeButton, &QToolButton::clicked, this, [this] {
        switchProfile(!m_advancedMode);
        // 立刻落盘：用户切到高级模式后直接关窗/被强杀，下次也应回到高级模式。
        (void)persistSettings();
    });
    connect(m_settingsButton, &QPushButton::clicked, this, &HydrocapMainWindow::openSettings);
    connect(m_recordingListButton, &QPushButton::clicked, this,
            &HydrocapMainWindow::showRecordingList);
    connect(m_resolutionRow, &HydrocapResolutionRow::changed, this, [this] {
        updateResolutionHint();
    });

    connect(m_targetCombo, &QComboBox::currentIndexChanged, this, [this](int) {
        onTargetChanged();
        schedulePreviewRefresh();
    });
    connect(m_qualityCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        m_bitrateSpin->setEnabled(index == g_customQualityLevel);
    });
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int value) {
        m_volumeLabel->setText(QStringLiteral("%1%").arg(value));
    });
    connect(m_audioModeCombo, &QComboBox::currentIndexChanged, this,
            // 切音源时把当前设备 id 传回去：混音与单路共用一条"选中哪个扬声器/麦克风"的
            // 记忆，切回来不该把用户刚选的设备丢掉。
            [this](int index) {
                refreshAudioDeviceList(m_audioDeviceCombo->currentData().toString());
                if (m_quickCaptureBar) {
                    if (auto* quickAudio = m_quickCaptureBar->findChild<QPushButton*>(
                            QStringLiteral("quickAudioMode"))) {
                        const bool muted = index <= 0;
                        quickAudio->setIcon(icon(muted ? HydrocapIcon::VolumeMute : HydrocapIcon::Volume,
                                                 HydrocapFloatingSurface::iconColor()));
                        const QString tip =
                            tr("音频：%1（点击切换）").arg(m_audioModeCombo->currentText());
                        quickAudio->setToolTip(tip);
                        quickAudio->setAccessibleName(tip);
                    }
                }
            });

    // 100ms 刷新一次，按真实时间计算剩余秒数；只改显示，不依赖 tick 次数。
    m_countdownTimer.setInterval(100);
    connect(&m_countdownTimer, &QTimer::timeout, this, &HydrocapMainWindow::tickCountdown);

    // 窗口位置跟随用 SetWinEventHook 的事件，不在这里建轮询定时器；挂/摘都在
    // startCountdownWindowWatch()/stopCountdownWindowWatch()。

    connect(m_controller, &HydrocapSessionController::stateChanged, this,
            &HydrocapMainWindow::onStateChanged);
    connect(m_controller, &HydrocapSessionController::elapsedChanged, this,
            &HydrocapMainWindow::onElapsed);
    connect(m_controller, &HydrocapSessionController::metricsChanged, this,
            &HydrocapMainWindow::onMetrics);
    connect(m_controller, &HydrocapSessionController::finished, this, &HydrocapMainWindow::onFinished);
    connect(m_controller, &HydrocapSessionController::failed, this, &HydrocapMainWindow::onFailed);
    connect(m_controller, &HydrocapSessionController::warningOccurred, this,
            [this](const QString& message) { setHint(tr("提示：%1").arg(message)); });
    connect(m_controller, &HydrocapSessionController::inputActivitySaveFailed, this, [this] {
        showErrorNotice(this, tr("输入轨保存失败"), tr("视频已保存，输入事件文件写入失败。"));
    });
}

void HydrocapMainWindow::refreshDevices()
{
    // 记住当前选中的目标：刷新设备不该把用户刚选的屏换掉。
    const QString previousId = m_targetCombo->currentData().toString();
    // 第二路的选中项由 refreshAudioDeviceList() 自己记（它在清空之前读 currentData()），
    // 这里只传第一路。
    const QString previousAudio = m_audioDeviceCombo->currentData().toString();
    m_loadingTargets = true;
    m_targetCombo->blockSignals(true);
    m_targetCombo->clear();

    m_videoDevices.clear();
    if (m_runtime.devices != nullptr) {
        const auto devices = m_runtime.devices->videoDevices();
        if (devices.ok()) {
            // std::vector → QVector：Qt 没有从 std::vector 的赋值运算符。
            const auto& list = devices.value();
            m_videoDevices = QVector<port::HydrocapDeviceInfo>(list.begin(), list.end());
        }
    }

    for (const port::HydrocapDeviceInfo& device : m_videoDevices) {
        const QString name = QString::fromUtf8(device.displayName.data(),
                                               static_cast<int>(device.displayName.size()));
        // 每块屏就是一个"整屏录制"模式；data 仍是设备 id，采集层不用改。
        m_targetCombo->addItem(tr("整屏 · %1").arg(name), QString::fromStdString(device.id));
    }
    m_targetCombo->addItem(tr("自定义区域"), QStringLiteral("region"));
    // 窗口不预先枚举：下拉里列一堆没标题的句柄对用户没意义，点「选择」时现取。
    m_targetCombo->addItem(tr("指定窗口"), QStringLiteral("window"));

    int restored = -1;
    for (int index = 0; index < m_targetCombo->count(); ++index) {
        if (m_targetCombo->itemData(index).toString() == previousId) {
            restored = index;
            break;
        }
    }
    if (restored < 0) {
        // 没有记录就选默认设备（枚举器把主屏标成 isDefault）；一个设备都没有时落到
        // "自定义区域"，至少让人有办法录。
        restored = 0;
        for (int index = 0; index < m_videoDevices.size(); ++index) {
            if (m_videoDevices.at(index).isDefault) {
                restored = index;
                break;
            }
        }
    }
    m_targetCombo->setCurrentIndex(restored);
    m_targetCombo->blockSignals(false);

    m_audioDevices.clear();
    if (m_runtime.devices != nullptr) {
        const auto devices = m_runtime.devices->audioDevices();
        if (devices.ok()) {
            const auto& list = devices.value();
            m_audioDevices = QVector<port::HydrocapDeviceInfo>(list.begin(), list.end());
        }
    }
    refreshAudioDeviceList(previousAudio);

    onTargetChanged();
    m_loadingTargets = false;
}

void HydrocapMainWindow::refreshAudioDeviceList(const QString& preferredId)
{
    const auto mode = static_cast<HydrocapAudioMode>(m_audioModeCombo->currentData().toInt());

    const QString preferredId2 = m_audioDevice2Combo->currentData().toString();

    m_audioDeviceCombo->blockSignals(true);
    m_audioDeviceCombo->clear();
    m_audioDevice2Combo->blockSignals(true);
    m_audioDevice2Combo->clear();

    // 第二路只在混音时才有意义：别的模式下整行都不显示，免得"选了个系统声设备
    // 却没生效"这种情况看起来像 bug。行的显隐统一走 setRowVisible（标签一起收），
    const bool mixing = mode == HydrocapAudioMode::Mix;

    if (mode == HydrocapAudioMode::None) {
        m_audioDeviceCombo->addItem(tr("（不录制声音）"), QString());
        m_audioDeviceCombo->setEnabled(false);
        m_audioDeviceCombo->blockSignals(false);
        m_audioDevice2Combo->setEnabled(false);
        m_audioDevice2Combo->blockSignals(false);
        return;
    }

    m_audioDeviceCombo->setEnabled(true);

    // 空 id 表示"系统默认设备"：会话层对空 deviceId 就是按默认设备解析的。
    // 混音时第一路固定是麦克风，回环那一路在下面那个下拉里。
    const bool wantLoopback = mode == HydrocapAudioMode::System;
    m_audioDeviceCombo->addItem(wantLoopback ? tr("默认系统输出") : tr("默认麦克风"),
                                QString());
    for (const port::HydrocapDeviceInfo& device : m_audioDevices) {
        if (device.isLoopback != wantLoopback) {
            continue;
        }
        const QString name = QString::fromUtf8(device.displayName.data(),
                                               static_cast<int>(device.displayName.size()));
        m_audioDeviceCombo->addItem(name, QString::fromStdString(device.id));
    }

    if (!preferredId.isEmpty()) {
        const int index = m_audioDeviceCombo->findData(preferredId);
        if (index >= 0) {
            m_audioDeviceCombo->setCurrentIndex(index);
        }
    }
    m_audioDeviceCombo->blockSignals(false);

    if (mixing) {
        m_audioDevice2Combo->setEnabled(true);
        // 第二路固定是回环（系统声）：validate() 要求一路输入一路回环。
        m_audioDevice2Combo->addItem(tr("默认系统输出"), QString());
        for (const port::HydrocapDeviceInfo& device : m_audioDevices) {
            if (!device.isLoopback) {
                continue;
            }
            const QString name = QString::fromUtf8(device.displayName.data(),
                                                   static_cast<int>(device.displayName.size()));
            m_audioDevice2Combo->addItem(name, QString::fromStdString(device.id));
        }
        if (!preferredId2.isEmpty()) {
            const int index = m_audioDevice2Combo->findData(preferredId2);
            if (index >= 0) {
                m_audioDevice2Combo->setCurrentIndex(index);
            }
        }
    } else {
        m_audioDevice2Combo->setEnabled(false);
        // 非混音时也放一个占位项：空下拉的 currentData() 是无效值，
        // collectSettings() 直接 toString() 会拿到空字符串，虽然恰好等于"默认"，
        // 但那是碰巧，不是设计。
        m_audioDevice2Combo->addItem(tr("（仅混音时使用）"), QString());
    }
    m_audioDevice2Combo->blockSignals(false);
}

void HydrocapMainWindow::applySettings(const HydrocapRecordingSettings& settings)
{
    m_previewSnapping = settings.previewSnapping;
    m_previewOverlapSnapping = settings.previewOverlapSnapping;
    const bool backendChanged = m_previewBackend != settings.previewBackend;
    m_previewBackend = settings.previewBackend;
    if (m_previewLabel) {
        if (backendChanged || (m_previewTap && m_previewTap->gpuEnabled)) {
            stopPreviewCapture();
        }
        m_previewLabel->discardGpuFrame();
        m_previewLabel->setPreviewBackend(m_previewBackend);
    }
    m_inheritFullSources = settings.inheritFullSources;
    // 每个下拉框都按"认得就用、不认得退回默认项"处理：currentIndex 留在 -1 的话，
    // 界面上那一栏是空白，`currentData()` 给出无效值，点开始才会报一个和界面无关的错。
    const auto selectByData = [](QComboBox* combo, const QVariant& item, int fallback) {
        const int index = combo->findData(item);
        combo->setCurrentIndex(index >= 0 ? index : fallback);
    };

    // 回退项也按数据查：写死的 3 在别人往帧率表里插一项之后就不再是 30 fps 了。
    selectByData(m_fpsCombo, settings.frameRate,
                 std::max(m_fpsCombo->findData(g_defaultFrameRate), 0));
    m_resolutionRow->setResolution(settings.resolutionWidth, settings.resolutionHeight);

    // 配置里存的是 CRF（0 表示自定义码率），下拉框按序号，得反查 `g_qualityLevels`。
    const int qualityLevel = qualityLevelForCrf(settings.quality);
    m_qualityCombo->setCurrentIndex(qualityLevel);
    m_bitrateSpin->setEnabled(qualityLevel == g_customQualityLevel);
    m_bitrateSpin->setValue(settings.bitrateKbps);
    m_queueMemoryLimitMb = settings.queueMemoryLimitMb;

    selectByData(m_audioModeCombo, static_cast<int>(settings.audioMode), 0);
    // 音源切换会重建设备列表（`currentIndexChanged` → `refreshAudioDeviceList`），
    // 所以第二路的选中项必须在这之后再塞回去，否则会被刚重建的列表冲掉。
    refreshAudioDeviceList(settings.audioDeviceId);
    if (settings.audioMode == HydrocapAudioMode::Mix && !settings.audioDeviceId2.isEmpty()) {
        const int index = m_audioDevice2Combo->findData(settings.audioDeviceId2);
        if (index >= 0) {
            m_audioDevice2Combo->setCurrentIndex(index);
        }
    }
    m_volumeSlider->setValue(qRound(settings.volume * 100.0));
    m_volumeLabel->setText(QStringLiteral("%1%").arg(m_volumeSlider->value()));
    m_cursorCheck->setChecked(settings.drawCursor);
    m_regionFrameVisible = settings.regionFrameVisible;
    if (m_regionFrameCheck != nullptr) {
        QSignalBlocker blocker(m_regionFrameCheck);
        m_regionFrameCheck->setChecked(m_regionFrameVisible);
    }
    selectByData(m_backendCombo, static_cast<int>(settings.captureBackend), 0);
    selectByData(m_encoderCombo, static_cast<int>(settings.encoderPreference), 0);
    m_recordInputActivity = settings.recordInputActivity;
    m_clickHighlightCheck->setChecked(settings.clickHighlight);
    m_showClickHighlightOnScreen = settings.showClickHighlightOnScreen;
    m_clickHighlightWidth = settings.clickHighlightWidth;
    m_clickRadiusSpin->setValue(settings.clickHighlightRadius);
    m_clickDurationSpin->setValue(settings.clickHighlightDurationMs);
    m_clickColor = settings.clickHighlightColor;
    applyColorSwatch(m_clickColorButton, tr("光圈颜色"), m_clickColor);
    m_clickShadowColor = settings.clickHighlightShadowColor;
    applyColorSwatch(m_clickShadowColorButton, tr("光圈阴影色"), m_clickShadowColor);
    // `setChecked()` 没改变状态时不会发 `toggled`，那几个控件的可用性得在这里对一次。
    m_clickRadiusSpin->setEnabled(settings.clickHighlight);
    m_clickDurationSpin->setEnabled(settings.clickHighlight);
    m_clickColorButton->setEnabled(settings.clickHighlight);
    m_clickShadowColorButton->setEnabled(settings.clickHighlight);
    selectByData(m_countdownCombo, settings.countdownSeconds, 0);
    m_countdownBackground = settings.countdownBackground;
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->setBackgroundColor(m_countdownBackground);
    }
    selectByData(m_containerCombo, settings.container, 0);
    m_templateEdit->setText(settings.nameTemplate);
    m_directoryEdit->setText(QDir::toNativeSeparators(settings.directory));
    m_minimizeMode = settings.minimizeMode;
    m_closeToTray = settings.closeToTray;
    m_floatingBarHighBand = settings.floatingBarHighBand && isWindowBandSupported();
    syncCaptureWindowBand();
    setAdvancedMode(settings.advancedMode);

    // 画中画参数没有出现在主窗口面板里，但必须在这里接住：设置对话框改的是同一份
    // 配置，主窗口如果只保留默认值，下次 collectSettings() 就会把它覆盖回去。
    if (settings.cameraEnabled != m_cameraEnabled || settings.cameraDeviceId != m_cameraDeviceId) {
        stopPreviewCamera();
    }
    m_cameraEnabled = settings.cameraEnabled;
    m_cameraDeviceId = settings.cameraDeviceId;
    m_cameraMargin = settings.cameraMargin;
    m_cameraOptions.corner = settings.cameraCorner;
    m_cameraOptions.scale = settings.cameraScale;
    m_cameraOptions.margin = settings.cameraMargin;
    m_cameraOptions.mirror = settings.cameraMirror;
    m_cameraOptions.hasCustomRect = settings.cameraHasRect;
    m_cameraOptions.rectX = settings.cameraRectX;
    m_cameraOptions.rectY = settings.cameraRectY;
    m_cameraOptions.rectWidth = settings.cameraRectWidth;
    m_cameraPreview = settings.cameraPreview;
    m_cameraClickThrough = settings.cameraClickThrough;
    migrateLegacySourceRows();
    refreshSourceList();
    if (m_camera != nullptr) {
        m_camera->setOptions(m_cameraOptions);
    }
    syncRegionFrame();
}

void HydrocapMainWindow::restoreDeviceSelection(const HydrocapRecordingSettings& settings)
{
    if (!settings.windowId.isEmpty()) {
        // 窗口优先。句柄跨进程重启就失效，所以这里只"试着恢复"：能拿到标题就说明还活着，
        // 拿不到就清掉句柄、明确要求重选——别让人以为还在录那个窗口。
        m_windowId = settings.windowId;
        m_captureMode = CaptureMode::Window;
        const int index = m_targetCombo->findData(QStringLiteral("window"));
        if (index >= 0) {
            m_targetCombo->setCurrentIndex(index);
        }
        const HWND window =
            reinterpret_cast<HWND>(static_cast<std::uintptr_t>(settings.windowId.toULongLong()));
        if (window == nullptr || IsWindow(window) == FALSE) {
            m_windowId.clear();
            setHint(tr("上次录制的窗口已关闭，请点击「选择」重新选取"));
        }
    } else if (settings.regionEnabled && !settings.region.isEmpty()) {
        m_region = settings.region;
        m_windowId.clear();
        m_captureMode = CaptureMode::Region;
        const int index = m_targetCombo->findData(QStringLiteral("region"));
        if (index >= 0) {
            m_targetCombo->setCurrentIndex(index);
        }
    } else {
        const int index = m_targetCombo->findData(settings.videoDeviceId);
        m_targetCombo->setCurrentIndex(index >= 0 ? index : 0);
        m_captureMode = CaptureMode::Monitor;
        m_windowId.clear();
    }

    // 音频设备列表只在有声音时才枚举；按 id 选不中就保留"系统默认"那一项。
    if (settings.audioMode != HydrocapAudioMode::None) {
        refreshAudioDeviceList(settings.audioDeviceId);
        // 第二路（系统回环）同理：混音时才有它，选不中就留在"默认系统输出"。
        if (settings.audioMode == HydrocapAudioMode::Mix && !settings.audioDeviceId2.isEmpty()) {
            const int index = m_audioDevice2Combo->findData(settings.audioDeviceId2);
            if (index >= 0) {
                m_audioDevice2Combo->setCurrentIndex(index);
            }
        }
    }

    updateTargetModeUi();
    updateResolutionHint();
}

bool HydrocapMainWindow::persistSettings()
{
    // 存不下不影响录制，所以这里不弹窗、也不写提示行：写在这里的提示会被调用点后面的
    // `setHint()` 或者窗口析构抹掉，等于写了一条永远看不到的消息。怎么让人看见交给调用方。
    return m_settingsStore.save(collectSettings(), &m_inactiveSources);
}

void HydrocapMainWindow::applySourceProfile(const HydrocapRecordingSettings& settings)
{
    m_region = {};
    applySettings(settings);
    restoreDeviceSelection(settings);
    migrateScreenSource();
    refreshSourceList();
    schedulePreviewRefresh();
}

void HydrocapMainWindow::switchProfile(bool advanced)
{
    auto active = collectSettings();
    if (m_inheritFullSources) {
        setAdvancedMode(advanced);
        migrateLegacySourceRows();
        migrateScreenSource();
        refreshSourceList();
        return;
    }
    auto next = withSharedRecordingSettings(m_inactiveSources, active);
    next.advancedMode = advanced;
    m_inactiveSources = std::move(active);
    applySourceProfile(next);
}

void HydrocapMainWindow::showSaveFailure(const QString& title)
{
    const QString detail = m_settingsStore.lastError();
    // 浮动提示消失后，状态行仍保留保存失败信息。
    setHint(tr("%1：%2").arg(title, detail));
    showErrorNotice(this, title,
                         tr("参数已生效，但未能写入配置文件：%1\n"
                            "下次启动将恢复为上一次保存的配置，请检查配置目录是否可写。")
                             .arg(detail));
}

void HydrocapMainWindow::onTargetChanged()
{
    const QString target = m_targetCombo->currentData().toString();
    if (target == QStringLiteral("region")) {
        m_captureMode = CaptureMode::Region;
    } else if (target == QStringLiteral("window")) {
        m_captureMode = CaptureMode::Window;
    } else {
        m_captureMode = CaptureMode::Monitor;
    }

    // 离开窗口模式就清掉旧句柄：否则"切到 2 号屏"后配置里还留着 windowId，
    // 下次启动 restoreDeviceSelection() 又按窗口恢复。
    if (m_captureMode != CaptureMode::Window) {
        m_windowId.clear();
    }

    updateTargetModeUi();
    updateResolutionHint();

    // 这里只提示下一步，**绝不**主动弹选择器：用户选模式时可能只是想先看看。
    // 只清理本函数写过的那两句，别把"参数未能保存"这类更重要的提示抹掉。
    if (!m_loadingTargets) {
        const QString areaHint = tr("点击「选择」框选要录制的区域");
        const QString windowHint = tr("点击「选择」选择要录制的窗口");
        const QString current = m_hintLabel->text();
        if (m_captureMode == CaptureMode::Region) {
            if (m_region.isEmpty()) {
                setHint(areaHint);
            } else if (current == areaHint || current == windowHint) {
                setHint(QString());
            }
        } else if (m_captureMode == CaptureMode::Window) {
            if (m_windowId.isEmpty()) {
                setHint(windowHint);
            } else if (current == areaHint || current == windowHint) {
                setHint(QString());
            }
        } else if (current == areaHint || current == windowHint) {
            setHint(QString());
        }
    }
}

void HydrocapMainWindow::chooseTarget()
{
    if (m_screenSourceEditor != nullptr) {
        m_screenSourceEditor->done(QDialog::Accepted + 1);
        return;
    }
    switch (m_captureMode) {
    case CaptureMode::Region: chooseRegion(); break;
    case CaptureMode::Window: chooseWindow(); break;
    case CaptureMode::Monitor: break; // "选择"按钮在整屏模式下禁用
    }
}

void HydrocapMainWindow::updateTargetModeUi()
{
    if (m_selectButton == nullptr) {
        return;
    }
    switch (m_captureMode) {
    case CaptureMode::Monitor:
        m_selectButton->setEnabled(false);
        m_selectButton->setText(tr("选择…"));
        m_selectButton->setIcon(icon(HydrocapIcon::Crop));
        m_selectButton->setToolTip(tr("整屏模式无需选择；请先将录制模式切换为区域或窗口"));
        break;
    case CaptureMode::Region:
        m_selectButton->setEnabled(true);
        m_selectButton->setText(tr("选择…"));
        m_selectButton->setIcon(icon(HydrocapIcon::Crop));
        m_selectButton->setToolTip(tr("框选要录制的区域"));
        break;
    case CaptureMode::Window:
        m_selectButton->setEnabled(true);
        m_selectButton->setText(tr("选择…"));
        m_selectButton->setIcon(icon(HydrocapIcon::Video));
        m_selectButton->setToolTip(tr("打开窗口列表，选择要录制的窗口"));
        break;
    }
    syncRegionFrame();
}

void HydrocapMainWindow::syncRegionFrame()
{
    refreshTargetWindowWatch();
    if (m_regionFrameOverlay == nullptr) {
        return;
    }
    if (!m_regionFrameVisible) {
        m_regionFrameOverlay->hideFrame();
        return;
    }
    if (m_independentScreenshot && m_independentScreenshot->isVisible()) {
        // 截图编辑器自己显示选区，不叠加录制范围提示框。
        m_regionFrameOverlay->hideFrame();
        return;
    }
    const bool activeRecording = m_hotkeyOverrideActive || m_prepareInFlight
        || m_countdownTimer.isActive() || m_controller->isBusy() || m_teardownPending
        || m_recordingWindowStateEntered;
    const bool hotkeyBarVisible = m_quickCaptureBar && m_quickCaptureBar->isVisible();
    const auto showTarget = [this](const QRect& target) {
        if (target.isEmpty()) {
            m_regionFrameOverlay->hideFrame();
            return;
        }
        m_regionFrameOverlay->showFor(target);
    };
    if (activeRecording) {
        showTarget(countdownTargetRect());
        return;
    }
    if (hotkeyBarVisible) {
        showTarget(hotkeyTargetRect(m_hotkeyRecordMode));
        return;
    }
    if (!isVisible() || isMinimized()) {
        m_regionFrameOverlay->hideFrame();
        return;
    }
    showTarget(hotkeyTargetRect(HotkeyRecordMode::CurrentConfig));
}

quintptr HydrocapMainWindow::activeTargetWindowHandle() const
{
    // 快捷键工具栏显示或覆盖目标生效时，窗口目标以快捷键那套选择为准；CurrentConfig
    // 用的是主界面配置，继续往下走。
    const bool hotkeyMode = m_hotkeyOverrideActive
        || (m_quickCaptureBar && m_quickCaptureBar->isVisible());
    if (hotkeyMode && m_hotkeyRecordMode != HotkeyRecordMode::CurrentConfig) {
        if (m_hotkeyRecordMode != HotkeyRecordMode::Window || m_hotkeyWindowId.isEmpty()) {
            return 0;
        }
        return static_cast<quintptr>(m_hotkeyWindowId.toULongLong());
    }
    if (const auto* layer = screenInputLayer()) {
        const auto target = sourceLayerConfig(*layer);
        if (target.value(QStringLiteral("mode")).toString() == QStringLiteral("window")) {
            return static_cast<quintptr>(target.value(QStringLiteral("window")).toString().toULongLong());
        }
        return 0;
    }
    if (m_captureMode != CaptureMode::Window || m_windowId.isEmpty()) {
        return 0;
    }
    return static_cast<quintptr>(m_windowId.toULongLong());
}

void HydrocapMainWindow::refreshTargetWindowWatch()
{
    const quintptr desired = activeTargetWindowHandle();
    const bool active = m_hotkeyOverrideActive || m_prepareInFlight || m_countdownTimer.isActive()
        || m_controller->isBusy() || m_teardownPending || m_recordingWindowStateEntered;
    const bool hotkeyBarVisible = m_quickCaptureBar && m_quickCaptureBar->isVisible();
    const bool idleFrameVisible = isVisible() && !isMinimized() && m_regionFrameVisible
        && !(m_independentScreenshot && m_independentScreenshot->isVisible());
    const bool wanted = desired != 0 && (active || hotkeyBarVisible || idleFrameVisible);
    if (!wanted) {
        stopCountdownWindowWatch();
        return;
    }
    if (m_countdownWindowHook != 0 && m_countdownWatchedWindow == desired) {
        return;
    }
    startCountdownWindowWatch();
}

void HydrocapMainWindow::scheduleTargetFollow()
{
    // 拖动/缩放时 WinEvent 可能一秒来几十上百条；只保留一个待执行的刷新，
    // 下一次事件不会把已经排好的刷新再往后推，避免快速拖动时"越拖越落后"。
    if (!m_targetFollowTimer.isActive()) {
        m_targetFollowTimer.start();
    }
}

void HydrocapMainWindow::followTargetGeometry()
{
    const QRect target = countdownTargetRect();
    if (m_countdownOverlay != nullptr && m_countdownTimer.isActive()) {
        m_countdownOverlay->setTargetRect(target);
    }
    syncRegionFrame();
    if (m_floatingBar != nullptr && m_floatingBar->isVisible()
        && !m_floatingBarUserPositioned && !target.isEmpty()) {
        placeFloatingBarInTarget();
    }
    if (m_annotationActive) {
        placeAnnotationWindows();
    }
}

void HydrocapMainWindow::clearHotkeyOverride()
{
    if (!m_hotkeyOverrideActive) {
        return;
    }
    m_hotkeyOverrideActive = false;
    syncRegionFrame();
}

QRect HydrocapMainWindow::hotkeyTargetRect(HotkeyRecordMode mode) const
{
    const QVector<HydrocapScreenMap> maps = screenMaps();
    if (mode == HotkeyRecordMode::Region && !m_hotkeyRegion.isEmpty()) {
        return physicalToLogical(m_hotkeyRegion, maps);
    }
    if (mode == HotkeyRecordMode::Window && !m_hotkeyWindowId.isEmpty()) {
        const HWND window = reinterpret_cast<HWND>(
            static_cast<std::uintptr_t>(m_hotkeyWindowId.toULongLong()));
        RECT client{};
        POINT origin{};
        if (window != nullptr && IsWindow(window) != FALSE
            && GetClientRect(window, &client) != FALSE
            && ClientToScreen(window, &origin) != FALSE) {
            const QRect physical(origin.x, origin.y, client.right - client.left,
                                 client.bottom - client.top);
            const QRect logical = physicalToLogical(physical, maps);
            if (!logical.isEmpty()) {
                return logical;
            }
        }
        RECT rect{};
        if (window != nullptr && GetWindowRect(window, &rect) != FALSE) {
            return physicalToLogical(
                QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top), maps);
        }
        return {};
    }
    if (mode == HotkeyRecordMode::CurrentConfig) {
        return mainTargetRect();
    }
    const QList<QScreen*> screens = QGuiApplication::screens();
    if (m_hotkeyScreenIndex >= 0 && m_hotkeyScreenIndex < screens.size()) {
        return screens[m_hotkeyScreenIndex]->geometry();
    }
    if (QScreen* screen = QGuiApplication::screenAt(QCursor::pos())) {
        return screen->geometry();
    }
    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        return screen->geometry();
    }
    return {};
}

bool HydrocapMainWindow::hotkeyTargetReady(HotkeyRecordMode mode) const
{
    switch (mode) {
    case HotkeyRecordMode::Full: {
        const QList<QScreen*> screens = QGuiApplication::screens();
        return m_hotkeyScreenIndex >= 0 && m_hotkeyScreenIndex < screens.size();
    }
    case HotkeyRecordMode::Region:
        return !m_hotkeyRegion.isEmpty();
    case HotkeyRecordMode::Window:
        if (m_hotkeyWindowId.isEmpty()) {
            return false;
        }
        return IsWindow(reinterpret_cast<HWND>(
            static_cast<std::uintptr_t>(m_hotkeyWindowId.toULongLong()))) != FALSE;
    case HotkeyRecordMode::CurrentConfig:
        return true;
    }
    return false;
}

void HydrocapMainWindow::chooseHotkeyRegion()
{
    if (m_regionFrameOverlay != nullptr) {
        m_regionFrameOverlay->hideFrame();
    }
    const bool wasVisible = isVisible();
    if (wasVisible) {
        hide();
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }
    const QRect selected = selectCaptureRegion(this);
    if (wasVisible) {
        show();
        raise();
        activateWindow();
    }
    if (!selected.isEmpty()) {
        m_hotkeyRegion = selected;
        m_hotkeyRecordMode = HotkeyRecordMode::Region;
    }
    syncRegionFrame();
}

void HydrocapMainWindow::chooseHotkeyWindow()
{
    const HWND window = reinterpret_cast<HWND>(pickCaptureWindow());
    if (window != nullptr && IsWindow(window) != FALSE) {
        m_hotkeyWindowId = QString::fromStdString(windowHandleToString(window));
        m_hotkeyRecordMode = HotkeyRecordMode::Window;
    }
    syncRegionFrame();
}

quintptr HydrocapMainWindow::pickCaptureWindow()
{
    // 窗口列表/全屏点选浮层打开期间先收起录制范围框，避免它压在列表或点选浮层上。
    if (m_regionFrameOverlay != nullptr) {
        m_regionFrameOverlay->hideFrame();
    }
    // "隐藏本程序窗口"现在在窗口列表里。勾选/取消时立即隐藏/恢复主窗口；
    // 列表和"点击选择…"共用这个状态；选完或取消后恢复。
    bool hideCurrent = false;
    bool mainHidden = false;
    const auto applyMainVisibility = [&](bool shouldHide) {
        if (shouldHide && !mainHidden && isVisible()) {
            hide();
            mainHidden = true;
        } else if (!shouldHide && mainHidden) {
            show();
            raise();
            activateWindow();
            mainHidden = false;
        }
    };

    quintptr selected = 0;
    // 列表的「点击选择…」用自定义 done() 结果关掉列表，再在列表之外开全屏点选；
    // 不用"藏起列表再嵌套 exec"——两个应用级模态窗口叠在一起容易抢不到焦点。
    constexpr int clickPickResult = QDialog::Accepted + 1;
    while (selected == 0) {
        HydrocapWindowPickerDialog dialog(nullptr);
        dialog.setHideCurrentWindow(hideCurrent);
        if (QScreen* screen = QGuiApplication::screenAt(QCursor::pos())) {
            dialog.move(screen->availableGeometry().center()
                        - QPoint(dialog.width() / 2, dialog.height() / 2));
        }

        QObject::connect(&dialog, &HydrocapWindowPickerDialog::hideCurrentChanged, &dialog,
                         [&](bool hide) {
                             hideCurrent = hide;
                             applyMainVisibility(hide);
                         });
        QObject::connect(&dialog, &HydrocapWindowPickerDialog::clickPickRequested, &dialog,
                         [&dialog, clickPickResult] { dialog.done(clickPickResult); });

        const int result = dialog.exec();
        if (result == QDialog::Accepted) {
            selected = dialog.selectedHandle();
            break;
        }
        if (result != clickPickResult) {
            break; // 取消
        }

        applyMainVisibility(hideCurrent);
        QVector<quintptr> blockers;
        if (!hideCurrent && isVisible()) {
            blockers.push_back(static_cast<quintptr>(winId()));
        }
        if (m_playerPage != nullptr && m_playerPage->isVisible()) {
            blockers.push_back(static_cast<quintptr>(m_playerPage->winId()));
        }

        HydrocapWindowPickerOverlay overlay(blockers, nullptr);
        if (overlay.exec() == QDialog::Accepted) {
            selected = overlay.selectedHandle();
        }
        // 浮层取消：循环会重新打开列表，用户可以继续从列表选或再点一次。
    }

    if (mainHidden) {
        show();
        raise();
        activateWindow();
    }

    syncRegionFrame();
    return selected;
}

void HydrocapMainWindow::chooseWindow()
{
    const HWND window = reinterpret_cast<HWND>(pickCaptureWindow());
    if (window == nullptr || IsWindow(window) == FALSE) {
        return;
    }

    m_windowId = QString::fromStdString(windowHandleToString(window));
    m_captureMode = CaptureMode::Window;
    m_region = QRect();

    // 下拉框切到"窗口"而不触发它的槽：目标已经定了，不必再走"模式变了"那一段。
    const int windowIndex = m_targetCombo->findData(QStringLiteral("window"));
    if (windowIndex >= 0) {
        m_targetCombo->blockSignals(true);
        m_targetCombo->setCurrentIndex(windowIndex);
        m_targetCombo->blockSignals(false);
    }

    updateTargetModeUi();
    updateResolutionHint();
    schedulePreviewRefresh();
    QString title = QString::fromStdString(windowTitleOf(window));    if (title.isEmpty()) {
        title = tr("（无标题）");
    }
    setHint(tr("已选择窗口「%1」。录制期间窗口被遮挡仍可录制；窗口最小化时画面将停止更新。").arg(title));
}

void HydrocapMainWindow::chooseRegion()
{
    // 先把主窗口藏起来，否则遮罩下面压着的是自己的窗口，框不准。
    const bool wasVisible = isVisible();
    if (wasVisible) {
        hide();
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }
    // 框选期间先收起提示框，否则它压在区域选择遮罩上，反而挡视线。
    if (m_regionFrameOverlay != nullptr) {
        m_regionFrameOverlay->hideFrame();
    }

    const QRect selected = selectCaptureRegion(this);

    if (wasVisible) {
        show();
        raise();
    }

    if (selected.isEmpty()) {
        setHint(tr("未选择区域"));
        syncRegionFrame();
        return;
    }

    m_region = selected;
    m_captureMode = CaptureMode::Region;

    // 把下拉框切到"区域"而不触发它的槽（区域已经有了，不必再走"模式变了"那一段）。
    const int regionIndex = m_targetCombo->findData(QStringLiteral("region"));
    if (regionIndex >= 0) {
        m_targetCombo->blockSignals(true);
        m_targetCombo->setCurrentIndex(regionIndex);
        m_targetCombo->blockSignals(false);
    }

    updateTargetModeUi();
    updateResolutionHint();
    schedulePreviewRefresh();
    setHint(tr("已选择区域 %1 × %2").arg(m_region.width()).arg(m_region.height()));
    syncRegionFrame();
}

bool HydrocapMainWindow::previewIsVisible() const
{
    if (!isVisible() || isMinimized() || !m_previewLabel->isVisible()) {
        return false;
    }
    if (!hasVisibleWindowArea(static_cast<quintptr>(effectiveWinId()))) {
        return false;
    }
    if (screenInputLayer() == nullptr && m_captureMode == CaptureMode::Window && !m_windowId.isEmpty()) {
        return hasVisibleWindowArea(static_cast<quintptr>(m_windowId.toULongLong()));
    }
    return true;
}

void HydrocapMainWindow::stopPreviewCapture()
{
    if (m_previewClickHook) {
        m_previewClickHook.reset();
        m_previewLabel->clearPreviewClicks();
    }
    if (m_previewSource != nullptr) {
        (void)m_previewSource->stop();
        m_previewSource.reset();
        m_previewTap.reset();
        m_lastPreviewFrame.reset();
    }
}

void HydrocapMainWindow::setPreviewInterval(int milliseconds)
{
    if (m_previewRefreshTimer->interval() != milliseconds) {
        m_previewRefreshTimer->setInterval(milliseconds);
    }
}

void HydrocapMainWindow::refreshPreview()
{
    if (!m_advancedMode || !isVisible()) {
        m_previewRefreshTimer->stop();
        stopPreviewCamera();
        if (!m_controller->isBusy() && !m_prepareInFlight && !m_countdownTimer.isActive()) {
            stopScreenSources();
        }
        stopPreviewCapture();
        return;
    }
    if (!m_previewVisibilityClock.isValid()
        || m_previewVisibilityClock.elapsed() >= kPreviewVisibilityIntervalMs) {
        m_previewVisible = previewIsVisible();
        m_previewVisibilityClock.start();
    }
    if (m_loadingTargets) {
        return;
    }
    if (!m_previewVisible) {
        if (m_editingSources && !isMinimized()) {
            m_previewVisibilityClock.invalidate();
        } else {
            stopPreviewCamera();
        }
        if (!m_controller->isBusy() && !m_prepareInFlight && !m_countdownTimer.isActive()) {
            stopScreenSources();
        }
        stopPreviewCapture();
        m_lastPreviewFrame.reset();
        m_previewLabel->showFrameStatus(tr("预览已暂停"));
        setPreviewInterval(kPreviewVisibilityIntervalMs);
        return;
    }
    const bool busy = m_controller->isBusy() || m_teardownPending || m_countdownTimer.isActive();
    if (!busy && m_startButton->isEnabled()) {
        refreshPreviewCamera();
        refreshScreenSources(true);
    }
    if (m_previewInFlight) {
        return;
    }
    if (!busy && m_screenshotInFlight) {
        return;
    }
    if (m_previewTap && m_previewTap->gpuEnabled && !m_previewLabel->canPresentNativeFrame()) {
        stopPreviewCapture();
        m_previewLabel->discardGpuFrame();
    }
    if (m_previewSource != nullptr && !m_previewSource->running()) {
        const auto reason = m_previewSource->lastError();
        const auto message = reason.message();
        stopPreviewCapture();
        m_previewLabel->showFrameStatus(tr("采集预览暂不可用"));
        m_previewLabel->setToolTip(QString::fromUtf8(message.data(), message.size()).toHtmlEscaped());
        setPreviewInterval(1000);
        return;
    }
    if (busy) {
        stopPreviewCapture();
    } else if (m_startButton->isEnabled() && m_previewSource == nullptr) {
        if (screenInputLayer() == nullptr
            && ((m_captureMode == CaptureMode::Region && m_region.isEmpty())
                || (m_captureMode == CaptureMode::Window && m_windowId.isEmpty()))) {
            m_previewLabel->showFrameStatus(tr("请选择要预览的区域或窗口"));
            setPreviewInterval(kPreviewVisibilityIntervalMs);
            return;
        }
        if (!m_runtime.sources) {
            m_previewLabel->showFrameStatus(tr("采集预览暂不可用"));
            setPreviewInterval(1000);
            return;
        }
        auto video = currentVideoTrack();
        video.format.frameRate = {kPreviewFrameRate, 1};
        auto created = m_runtime.sources->createVideoSource(video);
        if (created.ok()) {
            auto source = std::move(created).value();
            auto tap = std::make_unique<PreviewFrameSink>(*this);
            auto* desktop = dynamic_cast<capture::HydrocapDesktopVideoSource*>(source.get());
            if (desktop && desktop->supportsGpuPreview()) {
                if (auto* device = m_previewLabel->deviceForCapture()) {
                    tap->gpuEnabled = desktop->setPreviewDevice(device,
                        [sink = tap.get()](std::shared_ptr<ID3D11ShaderResourceView> view,
                                          media::HydrocapMediaTime pts) {
                            sink->onPreviewTexture(std::move(view), pts);
                        });
                }
            }
            if (desktop && recordingClickEnabled()) {
                auto hook = std::make_unique<capture::HydrocapMouseHook>();
                auto& hotspot = desktop->clickHotspot();
                if (hook->attach(hotspot).ok()) {
                    hotspot.clear();
                    m_previewClickHook = std::move(hook);
                    const auto window = reinterpret_cast<HWND>(
                        QString::fromStdString(video.windowId).toULongLong());
                    if (desktop->previewRegion().hasClickHighlight()) {
                        m_previewLabel->setPreviewClicks(desktop->previewRegion(), window, hotspot);
                    }
                } else {
                    setHint(tr("预览无法监听鼠标点击。"));
                }
            }
            if (source->start(*tap).ok()) {
                m_previewSource = std::move(source);
                m_previewTap = std::move(tap);
            } else {
                stopPreviewCapture();
                (void)source->stop();
            }
        }
        if (m_previewSource == nullptr) {
            m_previewLabel->showFrameStatus(tr("来源尚未就绪"));
            setPreviewInterval(1000);
            return;
        }
    }
    setPreviewInterval(kPreviewIntervalMs);
    presentLatestPreviewFrame(busy, true);
}

void HydrocapMainWindow::presentLatestPreviewFrame(bool recording, bool animateClicks)
{
    if (m_previewInFlight || !m_advancedMode || !isVisible() || !m_previewVisible
        || isMinimized() || m_loadingTargets
        || (!recording && (m_screenshotInFlight || m_controller->isBusy()
                           || m_teardownPending || m_countdownTimer.isActive()))) {
        return;
    }
    if (!recording && m_previewTap && m_previewLabel->canPresentNativeFrame()) {
        if (auto texture = m_previewTap->latestTexture()) {
            if (m_previewLabel->setGpuFrame(std::move(texture))) {
                m_lastPreviewFrame.reset();
                m_previewLabel->setToolTip(QString());
                syncPreviewDrawingGeometry();
            }
            if (animateClicks) {
                m_previewLabel->advancePreviewClicks();
            }
            return;
        }
    }
    const auto frame = recording ? (m_frameTap ? m_frameTap->latest() : std::nullopt)
                                 : (m_previewTap ? m_previewTap->latest() : std::nullopt);
    if (!frame || (m_lastPreviewFrame && frame->pts() == m_lastPreviewFrame->pts()
                                  && frame->buffer() == m_lastPreviewFrame->buffer())) {
        return;
    }
    const qreal pixelRatio = m_previewLabel->devicePixelRatioF();
    const QSize displaySize = m_previewLabel->contentsRect().size() * pixelRatio;
    if (displaySize.isEmpty()) {
        return;
    }

    m_lastPreviewFrame = frame;
    if (m_previewLabel->setNativeFrame(*frame, recording)) {
        m_previewLabel->setToolTip(QString());
        syncPreviewDrawingGeometry();
        return;
    }
    m_previewJobRevision = m_previewRevision;
    m_previewJobShowsRecording = recording;
    m_previewJobSourceSize = QSize(frame->format().width, frame->format().height);
    m_previewInFlight = true;
    m_previewWatcher->setFuture(QtConcurrent::run([frame = *frame, displaySize, pixelRatio] {
        auto grabbed = frameToImage(frame, displaySize);
        grabbed.image.setDevicePixelRatio(pixelRatio);
        return grabbed;
    }));
}

void HydrocapMainWindow::schedulePreviewRefresh()
{
    if (!m_advancedMode || m_loadingTargets) {
        return;
    }
    stopPreviewCapture();
    m_screenSourcesDirty = true;
    syncPreviewLayers();
    ++m_previewRevision;
    m_lastPreviewFrame.reset();
    m_previewVisibilityClock.invalidate();
    m_previewLabel->setToolTip(QString());
    m_previewLabel->showFrameStatus(tr("正在获取画面…"));
    if (isVisible()) {
        m_previewRefreshTimer->start(kPreviewIntervalMs);
    }
}

void HydrocapMainWindow::selectPreviewLayer(qsizetype index)
{
    for (int row = 0; row < m_sourcesList->count(); ++row) {
        auto* item = m_sourcesList->item(row);
        const QVariant layer = item->data(Qt::UserRole + 1);
        if (layer.isValid() && layer.toLongLong() == index) {
            m_sourcesList->setCurrentItem(item, QItemSelectionModel::ClearAndSelect);
            break;
        }
    }
}

void HydrocapMainWindow::selectPreviewSource(SourceKind kind)
{
    for (int row = 0; row < m_sourcesList->count(); ++row) {
        auto* item = m_sourcesList->item(row);
        if (item->data(Qt::UserRole).toInt() == static_cast<int>(kind)) {
            m_sourcesList->setCurrentItem(item, QItemSelectionModel::ClearAndSelect);
            return;
        }
    }
}

HydrocapMainWindow::SourceKind HydrocapMainWindow::selectedPreviewSource() const
{
    const auto* item = selectedSourceItem();
    return item ? static_cast<SourceKind>(item->data(Qt::UserRole).toInt()) : SourceKind::Screen;
}

void HydrocapMainWindow::savePreviewLayers()
{
    if (!persistSettings()) {
        showSaveFailure(tr("设置未能保存"));
    }
}

void HydrocapMainWindow::ensurePreviewDrawing()
{
    if (m_previewDrawing) {
        return;
    }
    m_previewDrawing = new HydrocapAnnotationOverlay(m_previewLabel);
    m_previewDrawing->setObjectName(QStringLiteral("previewDrawingCanvas"));
    m_previewDrawing->hide();
    m_previewLabel->setDrawing(m_previewDrawing);

    m_previewDrawingToolbar = new HydrocapAnnotationToolbar(this, HydrocapAnnotationToolbar::Mode::PreviewWindow);
    m_previewDrawingToolbar->setObjectName(QStringLiteral("previewDrawingToolbar"));
    m_previewDrawingToolbar->setAttribute(Qt::WA_ShowWithoutActivating);
    m_previewDrawingToolbar->hide();
    connect(m_previewDrawingToolbar, &HydrocapAnnotationToolbar::toolChanged,
            m_previewDrawing, &HydrocapAnnotationOverlay::setTool);
    connect(m_previewDrawingToolbar, &HydrocapAnnotationToolbar::colorChanged,
            m_previewDrawing, &HydrocapAnnotationOverlay::setColor);
    connect(m_previewDrawingToolbar, &HydrocapAnnotationToolbar::widthChanged,
            m_previewDrawing, &HydrocapAnnotationOverlay::setWidthPixels);
    connect(m_previewDrawingToolbar, &HydrocapAnnotationToolbar::undoRequested,
            m_previewDrawing, &HydrocapAnnotationOverlay::undo);
    connect(m_previewDrawingToolbar, &HydrocapAnnotationToolbar::clearRequested,
            m_previewDrawing, &HydrocapAnnotationOverlay::clear);
    const auto finish = [this] {
        setPreviewDrawingEditing(false);
        savePreviewLayers();
    };
    connect(m_previewDrawingToolbar, &HydrocapAnnotationToolbar::closeRequested, this, finish);
    connect(m_previewDrawing, &HydrocapAnnotationOverlay::closeRequested, this, finish);
    connect(m_previewDrawing, &HydrocapAnnotationOverlay::strokesChanged, this, [this] {
        const bool canUndo = m_previewDrawing->hasStrokes();
        m_previewDrawingToolbar->setCanUndo(canUndo);
        m_previewDrawingToolbar->setCanClear(canUndo);
        m_previewLabel->setDrawing((m_drawingEditLayer >= 0
                                    || (m_previewDrawingEnabled && !sourceHidden(SourceKind::Drawing)))
                                      ? m_previewDrawing : nullptr);
    });
    m_previewDrawingToolbar->setTool(m_previewDrawing->tool());
    m_previewDrawingToolbar->setColor(m_previewDrawing->color());
    m_previewDrawingToolbar->setWidthPixels(m_previewDrawing->widthPixels());
}

void HydrocapMainWindow::setPreviewDrawingEditing(bool editing)
{
    if (editing && m_drawingEditLayer < 0
        && (sourceHidden(SourceKind::Drawing) || sourceLocked(SourceKind::Drawing))) {
        return;
    }
    if (editing == m_previewDrawingEditing) {
        return;
    }
    m_previewDrawingEditing = editing;
    if (editing) {
        ensurePreviewDrawing();
        m_previewLabel->setDrawing(m_previewDrawing);
        m_previewDrawing->begin();
    } else {
        m_previewDrawing->end();
        if (m_drawingEditLayer >= 0 && m_drawingEditLayer < m_sourceLayers.size()) {
            auto& layer = m_sourceLayers[m_drawingEditLayer];
            QJsonObject config = sourceLayerConfig(layer);
            QJsonArray strokes;
            for (const QString& stroke : encodeDrawing(m_previewDrawing->snapshot())) {
                strokes.append(stroke);
            }
            config.insert(QStringLiteral("strokes"), strokes);
            layer.value = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
            m_previewDrawing->replaceStrokes(decodeDrawing(m_savedPrimaryDrawing));
            m_savedPrimaryDrawing.clear();
            m_drawingEditLayer = -1;
            syncPreviewLayers();
            m_previewLabel->setDrawing(m_previewDrawingEnabled && !sourceHidden(SourceKind::Drawing)
                                           ? m_previewDrawing : nullptr);
            m_previewLabel->update();
        }
    }
    syncPreviewDrawingGeometry();
    syncPreviewDrawingToolbar();
    if (editing) {
        m_previewDrawing->setFocus();
    }
    m_previewLabel->update();
}

void HydrocapMainWindow::syncPreviewDrawingGeometry()
{
    if (!m_previewDrawing) {
        return;
    }
    const QRect canvas = m_previewLabel->frameRect();
    m_previewDrawing->setVisible(m_previewDrawingEditing && !canvas.isEmpty());
    if (m_previewDrawingEditing && !canvas.isEmpty()) {
        m_previewDrawing->setGeometry(canvas);
    }
}

void HydrocapMainWindow::syncPreviewDrawingToolbar()
{
    if (!m_previewDrawingToolbar) {
        return;
    }
    if (!m_previewDrawingEditing || !m_advancedMode || !isVisible() || isMinimized()) {
        m_previewDrawingToolbar->hide();
        return;
    }
    if (!m_previewDrawingToolbarPositioned) {
        const QRect viewport = m_previewLabel->contentsRect();
        const QPoint desired = m_previewLabel->mapToGlobal(
            QPoint(viewport.center().x() - m_previewDrawingToolbar->width() / 2,
                   viewport.bottom() - m_previewDrawingToolbar->height() - 12));
        QPoint position = desired;
        if (const auto* toolbarScreen = QGuiApplication::screenAt(desired)) {
            const QRect workArea = toolbarScreen->availableGeometry();
            const int maxX = std::max(workArea.left(), workArea.right() - m_previewDrawingToolbar->width() + 1);
            const int maxY = std::max(workArea.top(), workArea.bottom() - m_previewDrawingToolbar->height() + 1);
            position = QPoint(std::clamp(position.x(), workArea.left(), maxX),
                              std::clamp(position.y(), workArea.top(), maxY));
        }
        m_previewDrawingToolbar->move(position);
        m_previewDrawingToolbarPositioned = true;
    }
    m_previewDrawingToolbar->show();
}

void HydrocapMainWindow::showPreviewLayerMenu(qsizetype index, const QPoint& globalPosition)
{
    if (index >= 0 && index < m_sourceLayers.size() && m_sourceLayers[index].locked) {
        return;
    }
    selectPreviewLayer(index);
    QMenu menu(this);
    const auto kind = m_sourceLayers[index].kind;
    auto* edit = menu.addAction(kind == SourceKind::Text ? tr("编辑文字与样式…")
        : kind == SourceKind::Screen ? tr("屏幕采集设置…")
        : kind == SourceKind::Camera ? tr("摄像头设置…")
        : kind == SourceKind::Drawing ? tr("继续绘图")
        : kind == SourceKind::Image ? tr("更换图片…") : tr("来源设置…"));
    const bool visual = sourceIsLayerKind(kind) || kind == SourceKind::Camera || kind == SourceKind::Drawing;
    auto* placement = visual ? menu.addAction(tr("位置与大小…")) : nullptr;
    auto* drawingSettings = kind == SourceKind::Drawing ? menu.addAction(tr("绘图来源设置…")) : nullptr;
    menu.addSeparator();
    auto* forward = menu.addAction(tr("上移一层"));
    auto* back = menu.addAction(tr("下移一层"));
    const int row = m_sourcesList->currentRow();
    forward->setEnabled(kind == SourceKind::Camera ? row + 1 < m_sourcesList->count()
                                                  : index + 1 < m_sourceLayers.size());
    back->setEnabled(kind == SourceKind::Camera ? row > 0 : index > 0);
    auto* rotate = menu.addAction(tr("顺时针旋转 90°"));
    rotate->setEnabled(visual && kind != SourceKind::Screen && kind != SourceKind::Camera);
    auto* reset = menu.addAction(tr("重置位置、大小与角度"));
    reset->setEnabled(visual);
    menu.addSeparator();
    auto* remove = menu.addAction(tr("移除"));
    const auto* action = menu.exec(globalPosition);
    if (action == nullptr) {
        return;
    }
    if (action == edit) {
        editSelectedSource();
    } else if (action == placement) {
        editLayerPlacement(index);
    } else if (action == drawingSettings) {
        auto& layer = m_sourceLayers[index];
        QDialog dialog(this);
        dialog.setWindowTitle(tr("绘图来源设置"));
        QFormLayout form(&dialog);
        QLineEdit name(layer.name, &dialog);
        form.addRow(tr("名称"), &name);
        auto* opacity = placementPercent(form, tr("不透明度"), {}, layer.appearance.opacity, 0, 100, &dialog);
        QCheckBox locked(tr("锁定笔画编辑"), &dialog);
        locked.setChecked(layer.drawingLocked);
        form.addRow(&locked);
        QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        form.addRow(&buttons);
        connect(&buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        if (dialog.exec() == QDialog::Accepted) {
            layer.name = name.text().trimmed().isEmpty() ? sourceDefaultName(kind) : name.text().trimmed();
            layer.appearance.opacity = opacity->value() / 100;
            layer.drawingLocked = locked.isChecked();
            refreshSourceList();
            savePreviewLayers();
        }
    } else if (action == remove) {
        removeSelectedSource();
    } else if (kind == SourceKind::Camera && (action == forward || action == back)) {
        moveSourceRow(row, row + (action == forward ? 2 : -1));
    } else if (action == reset && kind == SourceKind::Camera) {
        auto& layer = m_sourceLayers[index];
        auto config = sourceLayerConfig(layer);
        config.remove(QStringLiteral("custom"));
        layer.value = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
        m_previewLabel->setCameraLayerOptions(index, cameraSourceOptions(layer));
        m_previewCameraSourcesDirty = true;
        savePreviewLayers();
    } else if (action == forward || action == back) {
        // 保留自动排列图层的位置，调层级时只改变绘制先后。
        const QRect canvas = m_previewLabel->frameRect();
        if (!canvas.isEmpty()) {
            for (qsizetype layer = 0; layer < m_sourceLayers.size(); ++layer) {
                const auto bounds = m_previewLabel->layerRect(layer);
                if (m_sourceLayers[layer].kind != SourceKind::Camera
                    && !m_sourceLayers[layer].position && !bounds.isEmpty()) {
                    const auto offset = bounds.topLeft() - canvas.topLeft();
                    m_sourceLayers[layer].position =
                        QPointF(qreal(offset.x()) / canvas.width(), qreal(offset.y()) / canvas.height());
                }
            }
        }
        const qsizetype destination = index + (action == forward ? 1 : -1);
        m_sourceLayers.move(index, destination);
        refreshSourceList();
        selectPreviewLayer(destination);
        savePreviewLayers();
    } else {
        auto& layer = m_sourceLayers[index];
        if (action == rotate) {
            layer.rotation = std::remainder(layer.rotation + 90.0, 360.0);
        } else if (action == reset) {
            layer.position.reset();
            layer.scale = 1.0;
            layer.rotation = 0.0;
        }
        syncPreviewLayers();
        savePreviewLayers();
    }
}

void HydrocapMainWindow::editLayerPlacement(qsizetype index)
{
    auto& layer = m_sourceLayers[index];
    if (layer.kind == SourceKind::Camera) {
        editSelectedSource();
        return;
    }
    const QRectF canvas(m_previewLabel->frameRect());
    const QRectF bounds(m_previewLabel->layerRect(index));
    if (canvas.isEmpty() || bounds.isEmpty()) {
        setHint(tr("画面显示后即可调整来源的位置和大小。"));
        return;
    }

    const QScopedValueRollback editingSources(m_editingSources, true);
    const auto relative = relativeRect(bounds, canvas);
    QDialog dialog(this);
    dialog.setWindowTitle(tr("位置与大小"));
    QFormLayout form(&dialog);
    auto* x = placementPercent(form, tr("横向位置（相对画布宽度）"),
        QStringLiteral("layerPositionX"), relative.x(), -800, 800, &dialog);
    auto* y = placementPercent(form, tr("纵向位置（相对画布高度）"),
        QStringLiteral("layerPositionY"), relative.y(), -800, 800, &dialog);
    const double relativeWidth = bounds.width() / canvas.width();
    auto* width = placementPercent(form, tr("宽度（保持比例）"),
        QStringLiteral("layerWidth"), relativeWidth, 0.01, 600, &dialog);
    const QPointF initial(x->value(), y->value());
    const auto initialWidth = width->value();
    QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form.addRow(&buttons);
    connect(&buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() == QDialog::Accepted) {
        if (QPointF(x->value(), y->value()) != initial) {
            layer.position = QPointF(x->value(), y->value()) / 100;
        }
        if (width->value() != initialWidth) {
            layer.scale = std::clamp(layer.scale * width->value() / (100 * relativeWidth), 0.15, 6.0);
        }
        syncPreviewLayers();
        savePreviewLayers();
    }
}

void HydrocapMainWindow::showPreviewSourceMenu(SourceKind kind, const QPoint& globalPosition)
{
    selectPreviewSource(kind);
    QMenu menu(this);
    auto* edit = menu.addAction(kind == SourceKind::Screen ? tr("屏幕采集设置…")
        : kind == SourceKind::Camera ? tr("摄像头设置…") : tr("继续绘图"));
    QAction* cursor = nullptr;
    QAction* click = nullptr;
    if (kind == SourceKind::Screen) {
        if (m_cursorCheck->isChecked()) {
            cursor = menu.addAction(tr("鼠标指针设置…"));
        }
        if (m_clickHighlightCheck->isChecked()) {
            click = menu.addAction(tr("点击光圈设置…"));
        }
    }
    edit->setEnabled(!sourceLocked(kind));
    if (cursor) {
        cursor->setEnabled(!sourceLocked(SourceKind::Cursor));
    }
    if (click) {
        click->setEnabled(!sourceLocked(SourceKind::Click));
    }
    auto* reset = !sourceLocked(kind)
        ? menu.addAction(kind == SourceKind::Drawing ? tr("将绘图移到画布中央")
                                                     : tr("重置位置和大小")) : nullptr;
    auto* remove = kind != SourceKind::Screen ? menu.addAction(tr("移除录制源")) : nullptr;
    if (remove) {
        remove->setEnabled(!sourceLocked(kind));
    }
    const auto* action = menu.exec(globalPosition);
    if (action == edit) {
        editSelectedSource();
    } else if (action && action == cursor) {
        selectPreviewSource(SourceKind::Cursor);
        editSelectedSource();
    } else if (action && action == click) {
        selectPreviewSource(SourceKind::Click);
        editSelectedSource();
    } else if (action && action == reset) {
        if (kind == SourceKind::Screen) {
            m_screenPlacement = QRectF(0, 0, 1, 1);
            m_previewLabel->setScreenPlacement(m_screenPlacement);
        } else if (kind == SourceKind::Camera) {
            m_cameraOptions.hasCustomRect = false;
            m_previewLabel->setCameraPlacement(m_cameraOptions);
            if (m_camera) {
                m_camera->setOptions(m_cameraOptions);
            }
        } else if (m_previewDrawing) {
            const QRect frame = m_previewLabel->frameRect();
            auto strokes = m_previewDrawing->snapshot();
            const QRect bounds = annotationDirtyRect(strokes, frame.size(), false);
            if (!bounds.isEmpty() && !frame.isEmpty()) {
                const QPointF shift((frame.width() / 2.0 - bounds.center().x()) / frame.width(),
                                    (frame.height() / 2.0 - bounds.center().y()) / frame.height());
                for (auto& stroke : strokes) {
                    transformAnnotationStroke(stroke, QTransform::fromTranslate(shift.x(), shift.y()));
                }
                m_previewDrawing->replaceStrokes(std::move(strokes));
            }
        }
        savePreviewLayers();
    } else if (action && action == remove) {
        removeSelectedSource();
    }
}

bool HydrocapMainWindow::handlePreviewBoxDrag(const QMouseEvent& event)
{
    auto& drag = *m_previewBoxDrag;
    if (event.type() == QEvent::MouseButtonRelease && event.button() == Qt::LeftButton) {
        const bool changed = drag.changed;
        if (changed && drag.source == SourceKind::Camera && drag.layer < 0 && m_camera) {
            m_camera->setOptions(m_cameraOptions);
        }
        m_previewBoxDrag.reset();
        m_previewLabel->unsetCursor();
        m_previewLabel->setSnapGuides({});
        if (changed) {
            savePreviewLayers();
        }
        return true;
    }
    if (event.type() != QEvent::MouseMove || !(event.buttons() & Qt::LeftButton)) {
        return false;
    }
    const QRectF canvas(m_previewLabel->frameRect());
    if (canvas.isEmpty()) {
        return true;
    }
    QRectF bounds = drag.bounds;
    PreviewSnapGuides guides;
    const auto token = drag.layer >= 0 ? drag.layer : drag.source == SourceKind::Camera ? -1
        : drag.source == SourceKind::Drawing ? -2 : -3;
    const auto targets = m_previewSnapping ? m_previewLabel->snapTargets({token}) : QList<QRectF>{};
    const auto delta = event.position() - drag.press;
    if (drag.corner < 0) {
        bounds.translate(delta);
        if (m_previewSnapping) {
            bounds.translate(moveSnap(bounds, canvas, targets, m_previewOverlapSnapping, guides));
        }
    } else {
        const std::array corners{bounds.topLeft(), bounds.topRight(),
                                 bounds.bottomRight(), bounds.bottomLeft()};
        const auto anchor = corners[(drag.corner + 2) % 4];
        const auto diagonal = corners[drag.corner] - anchor;
        const qreal fraction = resizeFactor(anchor, diagonal, corners[drag.corner] + delta,
                                            canvas, m_previewSnapping, bounds, targets, m_previewOverlapSnapping, guides);
        const qreal maximum = std::min(canvas.width() / bounds.width(),
                                       canvas.height() / bounds.height());
        const qreal minimum = std::min(canvas.width() * 0.05 / bounds.width(), maximum);
        const qreal factor = std::clamp(fraction, minimum, maximum);
        if (factor != fraction) guides = {};
        const auto center = anchor + (bounds.center() - anchor) * factor;
        bounds.setSize(bounds.size() * factor);
        bounds.moveCenter(center);
    }
    if (drag.source == SourceKind::Camera) {
        if (drag.layer >= 0) {
            drag.changed |= applyCameraLayerPlacement(drag.layer, bounds, canvas);
        } else {
            drag.changed |= applyCameraPlacement(m_cameraOptions, bounds, canvas);
            m_previewLabel->setCameraPlacement(m_cameraOptions);
        }
    } else if (drag.source == SourceKind::Screen) {
        if (drag.corner >= 0 && m_previewSnapping) {
            const QRectF& start = drag.bounds;
            const std::array corners{start.topLeft(), start.topRight(), start.bottomRight(), start.bottomLeft()};
            if (snapsToFullCanvas(bounds, canvas, corners[(drag.corner + 2) % 4])) {
                bounds = canvas;
                guides = {};
                guides.lines = {{canvas.topLeft(), canvas.topRight()}, {canvas.topRight(), canvas.bottomRight()},
                                {canvas.bottomRight(), canvas.bottomLeft()}, {canvas.bottomLeft(), canvas.topLeft()}};
            }
        }
        const QRectF placement = relativeRect(bounds, canvas);
        drag.changed |= placement != m_screenPlacement;
        m_screenPlacement = placement;
        m_previewLabel->setScreenPlacement(m_screenPlacement);
    } else {
        const QPointF movement = bounds.topLeft() - drag.bounds.topLeft();
        if (!movement.isNull() || drag.changed) {
            const QPointF offset(movement.x() / canvas.width(), movement.y() / canvas.height());
            auto strokes = drag.strokes;
            for (auto& stroke : strokes) {
                transformAnnotationStroke(stroke, QTransform::fromTranslate(offset.x(), offset.y()));
            }
            m_previewDrawing->replaceStrokes(std::move(strokes));
            drag.changed = true;
        }
    }
    m_previewLabel->setSnapGuides(std::move(guides));
    return true;
}

bool HydrocapMainWindow::startGroupDrag(const QPointF& point, int handle)
{
    const auto selected = selectedSources();
    const QRectF groupBounds = m_previewLabel->groupBounds();
    if ((selected.size() < 2 && handle == -1) || groupBounds.isEmpty()) {
        return false;
    }
    GroupDrag drag;
    drag.press = point;
    drag.bounds = groupBounds;
    drag.handle = handle;
    for (const auto& [source, index] : selected) {
        if (sourceLocked(source, index) || sourceHidden(source, index)) {
            continue;
        }
        const QRectF bounds = m_previewLabel->sourceBounds(source, index);
        if (bounds.isEmpty()) {
            continue;
        }
        drag.items.append({source, index, bounds, index >= 0 ? m_sourceLayers[index].scale : 1.0,
                           index >= 0 ? m_sourceLayers[index].rotation : 0.0});
        if (source == SourceKind::Drawing && m_previewDrawing) {
            drag.strokes = m_previewDrawing->snapshot();
        }
    }
    if (drag.items.isEmpty()) {
        return false;
    }
    m_groupDrag = std::move(drag);
    if (handle == -1) {
        m_previewLabel->setCursor(Qt::ClosedHandCursor);
    }
    return true;
}

bool HydrocapMainWindow::handleGroupDrag(const QMouseEvent& event)
{
    auto& drag = *m_groupDrag;
    if (event.type() == QEvent::MouseButtonRelease && event.button() == Qt::LeftButton) {
        const bool changed = drag.changed;
        m_groupDrag.reset();
        m_previewLabel->unsetCursor();
        m_previewLabel->setSnapGuides({});
        if (changed) {
            if (m_camera) {
                m_camera->setOptions(m_cameraOptions);
            }
            savePreviewLayers();
        }
        return true;
    }
    if (event.type() != QEvent::MouseMove || !(event.buttons() & Qt::LeftButton)) {
        return false;
    }
    const QRectF canvas(m_previewLabel->frameRect());
    if (canvas.isEmpty()) {
        return true;
    }
    const QPointF delta = event.position() - drag.press;
    QList<qsizetype> moving;
    for (const auto& item : drag.items) {
        moving.append(item.layer >= 0 ? item.layer : item.kind == SourceKind::Camera ? -1
            : item.kind == SourceKind::Drawing ? -2 : -3);
    }
    const auto targets = m_previewSnapping ? m_previewLabel->snapTargets(moving) : QList<QRectF>{};
    PreviewSnapGuides guides;
    QTransform transform;
    qreal factor = 1.0;
    qreal degrees = 0.0;
    if (drag.handle >= 0) {
        const auto& group = drag.bounds;
        const std::array corners{group.topLeft(), group.topRight(), group.bottomRight(), group.bottomLeft()};
        const QPointF anchor = corners[(drag.handle + 2) % 4];
        const QPointF corner = corners[drag.handle];
        qreal minimum = 0.01;
        qreal maximum = 100.0;
        for (const auto& item : drag.items) {
            if (item.kind == SourceKind::Drawing) {
                continue;
            }
            const qreal widthLimit = canvas.width();
            const qreal heightLimit = canvas.height();
            maximum = std::min({maximum, widthLimit / item.bounds.width(),
                                heightLimit / item.bounds.height()});
            if (item.layer >= 0 && item.kind != SourceKind::Camera) {
                minimum = std::max(minimum, 0.15 / item.scale);
                maximum = std::min(maximum, 6.0 / item.scale);
            } else {
                const qreal minWidth = item.kind == SourceKind::Camera
                    ? std::min(widthLimit, std::max(16.0, 0.05 * canvas.width()))
                    : 0.05 * canvas.width();
                minimum = std::max(minimum, minWidth / item.bounds.width());
                if (item.kind == SourceKind::Screen) {
                    minimum = std::max(minimum, 0.05 * canvas.height() / item.bounds.height());
                }
            }
        }
        const auto fraction = resizeFactor(anchor, corner - anchor, corner + delta, canvas,
                                          m_previewSnapping, group, targets, m_previewOverlapSnapping, guides);
        factor = std::clamp(fraction, std::min(minimum, maximum), maximum);
        if (factor != fraction) guides = {};
        transform.translate(anchor.x(), anchor.y()).scale(factor, factor).translate(-anchor.x(), -anchor.y());
    } else if (drag.handle == -2) {
        const QPointF center = drag.bounds.center();
        const QPointF from = drag.press - center;
        const QPointF to = event.position() - center;
        degrees = (std::atan2(to.y(), to.x()) - std::atan2(from.y(), from.x()))
                  * 180.0 / std::numbers::pi;
        const qreal snapped = std::round(degrees / kRotationSnapStep) * kRotationSnapStep;
        if (m_previewSnapping && std::abs(snapped - degrees) <= kRotationSnapTolerance) {
            degrees = snapped;
            guides.angle = snapped;
            guides.lines.append(QLineF(center, center + QTransform().rotate(snapped).map(from)));
        }
        transform.translate(center.x(), center.y()).rotate(degrees).translate(-center.x(), -center.y());
    } else {
        const QPointF offset = m_previewSnapping
            ? moveSnap(drag.bounds.translated(delta), canvas, targets, m_previewOverlapSnapping, guides) : QPointF();
        transform = QTransform::fromTranslate(delta.x() + offset.x(), delta.y() + offset.y());
    }
    for (const auto& item : drag.items) {
        QRectF bounds(QPointF(), item.bounds.size() * factor);
        bounds.moveCenter(transform.map(item.bounds.center()));
        if (item.kind == SourceKind::Camera && item.layer >= 0) {
            (void)applyCameraLayerPlacement(item.layer, bounds, canvas);
        } else if (item.layer >= 0) {
            auto& layer = m_sourceLayers[item.layer];
            layer.position = relativeRect(bounds, canvas).topLeft();
            layer.scale = item.scale * factor;
            layer.rotation = std::remainder(item.rotation + degrees, 360.0);
        } else if (item.kind == SourceKind::Screen) {
            m_screenPlacement = relativeRect(bounds, canvas);
            m_previewLabel->setScreenPlacement(m_screenPlacement);
        } else if (item.kind == SourceKind::Camera) {
            (void)applyCameraPlacement(m_cameraOptions, bounds, canvas);
            m_previewLabel->setCameraPlacement(m_cameraOptions);
        } else if (item.kind == SourceKind::Drawing && m_previewDrawing) {
            auto strokes = drag.strokes;
            const QTransform frame = QTransform::fromScale(canvas.width(), canvas.height())
                * QTransform::fromTranslate(canvas.left(), canvas.top());
            const QTransform placement = frame * transform * frame.inverted();
            for (auto& stroke : strokes) {
                transformAnnotationStroke(stroke, placement, factor, degrees != 0.0);
            }
            m_previewDrawing->replaceStrokes(std::move(strokes));
        }
    }
    drag.changed = true;
    m_previewLabel->setSnapGuides(std::move(guides));
    syncPreviewLayers();
    return true;
}

bool HydrocapMainWindow::handlePreviewPointer(QEvent* event)
{
    if (!m_advancedMode || !m_sourcesDock->widget()->isEnabled()) {
        return false;
    }
    const auto type = event->type();
    if (type == QEvent::ContextMenu) {
        const auto* context = static_cast<QContextMenuEvent*>(event);
        const auto point = context->pos();
        if (!m_previewLabel->hasEditableFrame()) {
            return false;
        }
        if (m_previewLabel->drawingAt(point)) {
            showPreviewSourceMenu(SourceKind::Drawing, context->globalPos());
        } else if (const auto hit = m_previewLabel->layerAt(
                       point, !m_previewLabel->cameraRect().contains(point)); hit >= 0) {
            showPreviewLayerMenu(hit, context->globalPos());
        } else if (m_previewLabel->frameRect().contains(point)
                   || m_previewLabel->screenRect().contains(point)
                   || m_previewLabel->cameraRect().contains(point)) {
            const auto kind = m_previewLabel->cameraRect().contains(point)
                ? SourceKind::Camera : SourceKind::Screen;
            showPreviewSourceMenu(kind, context->globalPos());
        } else {
            return false;
        }
        return true;
    }
    if (type != QEvent::MouseButtonPress && type != QEvent::MouseButtonDblClick
        && type != QEvent::MouseButtonRelease && type != QEvent::MouseMove) {
        return false;
    }
    const auto* mouse = static_cast<QMouseEvent*>(event);
    if (m_groupDrag && handleGroupDrag(*mouse)) {
        return true;
    }
    if (m_previewBoxDrag && handlePreviewBoxDrag(*mouse)) {
        return true;
    }
    const QPointF point = mouse->position();
    const int groupHandle = m_previewLabel->groupHandleAt(point);
    if (groupHandle != -1) {
        if (type == QEvent::MouseButtonPress && mouse->button() == Qt::LeftButton
            && !(mouse->modifiers() & Qt::ControlModifier)
            && startGroupDrag(point, groupHandle)) {
            return true;
        }
        if (type == QEvent::MouseMove) {
            m_previewLabel->setCursor(groupHandle == -2 ? Qt::CrossCursor
                : groupHandle % 2 == 0 ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
            return false;
        }
    }
    if (type == QEvent::MouseButtonRelease && mouse->button() == Qt::LeftButton && m_dragLayer >= 0) {
        m_previewLabel->setSnapGuides({});
        if (m_layerDragChanged && m_previewSnapping && m_layerDragMode == LayerDragMode::Resize
            && m_dragLayer < m_sourceLayers.size()) {
            auto& layer = m_sourceLayers[m_dragLayer];
            const QRectF canvas(m_previewLabel->frameRect());
            if (layer.kind == SourceKind::Screen && layer.rotation == 0 && !canvas.isEmpty()
                && snapsToFullCanvas(m_previewLabel->layerRect(m_dragLayer), canvas, m_layerDragAnchor)) {
                auto settings = sourceLayerConfig(layer);
                settings.insert(QStringLiteral("canvas"), QJsonArray{0, 0, 1, 1});
                layer.value = QString::fromUtf8(QJsonDocument(settings).toJson(QJsonDocument::Compact));
                layer.position = QPointF();
                layer.scale = 1.0;
                syncPreviewLayers();
            }
        }
        m_dragLayer = -1;
        m_previewLabel->unsetCursor();
        if (m_layerDragChanged) {
            savePreviewLayers();
        }
        m_layerDragChanged = false;
        return true;
    }
    if (type == QEvent::MouseMove && m_dragLayer >= 0 && (mouse->buttons() & Qt::LeftButton)) {
        const QRect frame = m_previewLabel->frameRect();
        if (frame.isEmpty() || m_dragLayer >= m_sourceLayers.size()) {
            return true;
        }
        auto& layer = m_sourceLayers[m_dragLayer];
        auto bounds = m_layerDragStartBounds;
        PreviewSnapGuides guides;
        const auto targets = m_previewSnapping ? m_previewLabel->snapTargets({m_dragLayer}) : QList<QRectF>{};
        if (m_layerDragMode == LayerDragMode::Rotate) {
            const QPointF oldVector = m_layerDragStartPoint - bounds.center();
            const QPointF newVector = point - bounds.center();
            const qreal degrees = (std::atan2(newVector.y(), newVector.x())
                                - std::atan2(oldVector.y(), oldVector.x())) * 180.0 / std::numbers::pi;
            layer.rotation = std::remainder(m_layerDragStartRotation + degrees, 360.0);
            if (m_previewSnapping) {
                const qreal snapped = std::round(layer.rotation / kRotationSnapStep) * kRotationSnapStep;
                if (std::abs(snapped - layer.rotation) <= kRotationSnapTolerance) {
                    layer.rotation = snapped;
                    guides.angle = snapped;
                    const auto turn = QTransform().rotate(snapped - m_layerDragStartRotation);
                    guides.lines.append(QLineF(bounds.center(), bounds.center() + turn.map(oldVector)));
                }
            }
        } else {
            if (m_layerDragMode == LayerDragMode::Resize) {
                const QPointF diagonal = m_layerDragStartPoint - m_layerDragAnchor;
                const qreal fraction = resizeFactor(m_layerDragAnchor, diagonal, point, frame,
                    m_previewSnapping, bounds, targets, m_previewOverlapSnapping, guides);
                const qreal maximum = std::min({6.0 / m_layerDragStartScale,
                    frame.width() / bounds.width(), frame.height() / bounds.height()});
                const qreal factor = std::clamp(fraction,
                    std::min(0.15 / m_layerDragStartScale, maximum), maximum);
                if (factor != fraction) guides = {};
                const QPointF center = m_layerDragAnchor + (bounds.center() - m_layerDragAnchor) * factor;
                bounds.setSize(bounds.size() * factor);
                bounds.moveCenter(center);
                layer.scale = m_layerDragStartScale * factor;
            } else {
                bounds.moveTopLeft(point - m_layerDragOffset);
                if (m_previewSnapping) {
                    bounds.translate(moveSnap(sourceLayerTransform(bounds, layer.rotation).mapRect(bounds),
                                              frame, targets, m_previewOverlapSnapping, guides));
                }
            }
            const auto relative = bounds.topLeft() - frame.topLeft();
            layer.position = QPointF(std::clamp(relative.x() / frame.width(), -8.0, 8.0),
                                     std::clamp(relative.y() / frame.height(), -8.0, 8.0));
        }
        m_layerDragChanged = true;
        m_previewLabel->setSnapGuides(std::move(guides));
        syncPreviewLayers();
        return true;
    }

    const auto selected = m_previewLabel->selectedLayer();
    const auto selectedRect = m_previewLabel->layerRect(selected);
    bool overRotation = false;
    int corner = -1;
    if (!selectedRect.isEmpty()) {
        overRotation = m_previewLabel->canRotate(selected)
            && QLineF(point, m_previewLabel->rotationHandle(selected)).length() <= 8;
        const auto corners = m_previewLabel->layerCorners(selected);
        for (int index = 0; index < corners.size(); ++index) {
            if (QLineF(point, corners[index]).length() <= 8) {
                corner = index;
                break;
            }
        }
    }
    const QRectF camera(m_previewLabel->cameraRect());
    const QRectF screen = m_previewLabel->screenRect();
    const auto boxSource = selectedPreviewSource();
    const QRectF selectedBox = boxSource == SourceKind::Camera && selected < 0 ? camera
        : boxSource == SourceKind::Screen && selected < 0 ? screen : QRectF();
    int boxCorner = -1;
    if (selectedSourceItem() && !selectedBox.isEmpty() && !sourceLocked(boxSource)) {
        const std::array corners{selectedBox.topLeft(), selectedBox.topRight(),
                                 selectedBox.bottomRight(), selectedBox.bottomLeft()};
        for (int index = 0; index < static_cast<int>(corners.size()); ++index) {
            if (QLineF(point, corners[index]).length() <= 8) {
                boxCorner = index;
                break;
            }
        }
    }
    const bool drawingHit = !overRotation && corner < 0 && boxCorner < 0
        && m_previewLabel->drawingAt(point.toPoint());
    const qsizetype hit = overRotation || corner >= 0 ? selected
        : drawingHit || boxCorner >= 0 ? -1
        : m_previewLabel->layerAt(point.toPoint(), !camera.contains(point));
    const bool cameraHit = (boxCorner >= 0 && boxSource == SourceKind::Camera)
        || (boxCorner < 0 && hit < 0 && !drawingHit && camera.contains(point));
    const bool screenHit = (boxCorner >= 0 && boxSource == SourceKind::Screen)
        || (hit < 0 && !drawingHit && !cameraHit && screen.contains(point));
    if (type == QEvent::MouseMove) {
        if (overRotation) {
            m_previewLabel->setCursor(Qt::CrossCursor);
        } else if (corner >= 0) {
            m_previewLabel->setCursor(corner % 2 == 0 ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
        } else if (boxCorner >= 0) {
            m_previewLabel->setCursor(boxCorner % 2 == 0 ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor);
        } else if ((hit >= 0 && !m_sourceLayers[hit].locked)
                   || (cameraHit && !sourceLocked(SourceKind::Camera))
                   || (screenHit && !sourceLocked(SourceKind::Screen))
                   || (drawingHit && !sourceLocked(SourceKind::Drawing))) {
            m_previewLabel->setCursor(Qt::OpenHandCursor);
        } else {
            m_previewLabel->unsetCursor();
        }
        return false;
    }
    if (mouse->button() != Qt::LeftButton || type == QEvent::MouseButtonRelease) {
        return false;
    }
    const auto clickedSource = hit >= 0 ? m_sourceLayers[hit].kind
        : drawingHit ? SourceKind::Drawing : cameraHit ? SourceKind::Camera : SourceKind::Screen;
    if (type == QEvent::MouseButtonPress && (mouse->modifiers() & Qt::ControlModifier)
        && (hit >= 0 || drawingHit || cameraHit || screenHit)) {
        for (int i = 0; i < m_sourcesList->count(); ++i) {
            auto* row = m_sourcesList->item(i);
            const auto index = row->data(Qt::UserRole + 1);
            if (row->data(Qt::UserRole).toInt() == static_cast<int>(clickedSource)
                && (index.isValid() ? index.toLongLong() : -1) == hit) {
                row->setSelected(!row->isSelected());
                break;
            }
        }
        return true;
    }
    if (type == QEvent::MouseButtonPress) {
        const auto selectedSourcesNow = selectedSources();
        const bool selectedHit = selectedSourcesNow.contains({clickedSource, hit})
            && !sourceLocked(clickedSource, hit);
        const bool insideGroup = hit < 0 && !cameraHit && !drawingHit
            && m_previewLabel->groupBounds().contains(point);
        if ((selectedHit || insideGroup) && startGroupDrag(point)) {
            return true;
        }
    }
    if (hit < 0) {
        if (!m_previewLabel->hasEditableFrame()
            || (boxCorner < 0 && !cameraHit && !screenHit && !drawingHit
                && !m_previewLabel->frameRect().contains(point.toPoint()))) {
            return false;
        }
        const auto source = drawingHit ? SourceKind::Drawing
            : cameraHit ? SourceKind::Camera : SourceKind::Screen;
        selectPreviewSource(source);
        if (sourceLocked(source)) {
            return true;
        }
        if (type == QEvent::MouseButtonDblClick && boxCorner < 0) {
            editSelectedSource();
        } else if (drawingHit) {
            m_previewBoxDrag = PreviewBoxDrag{source, m_previewLabel->drawingRect(), point,
                                               -1, false, m_previewDrawing->snapshot()};
        } else if (cameraHit || screenHit) {
            m_previewBoxDrag = PreviewBoxDrag{source, cameraHit ? camera : screen, point,
                                               boxCorner, false, {}};
        }
        return true;
    }
    selectPreviewLayer(hit);
    if (m_sourceLayers[hit].locked) {
        return true;
    }
    if (type == QEvent::MouseButtonDblClick && !overRotation
        && (corner < 0 || clickedSource == SourceKind::Drawing)) {
        m_dragLayer = -1;
        editSelectedSource();
        return true;
    }

    if (clickedSource == SourceKind::Camera) {
        m_previewBoxDrag = PreviewBoxDrag{clickedSource, m_previewLabel->layerRect(hit), point,
                                         corner, false, {}, hit};
        if (corner < 0) {
            m_previewLabel->setCursor(Qt::ClosedHandCursor);
        }
        return true;
    }

    m_dragLayer = hit;
    m_layerDragChanged = false;
    m_layerDragStartBounds = QRectF(m_previewLabel->layerRect(hit));
    m_layerDragStartPoint = point;
    m_layerDragStartScale = m_sourceLayers[hit].scale;
    m_layerDragStartRotation = m_sourceLayers[hit].rotation;
    if (overRotation) {
        m_layerDragMode = LayerDragMode::Rotate;
    } else if (corner >= 0) {
        m_layerDragMode = LayerDragMode::Resize;
        const auto corners = m_previewLabel->layerCorners(hit);
        m_layerDragAnchor = corners[(corner + 2) % 4];
        m_layerDragStartPoint = corners[corner];
    } else {
        m_layerDragMode = LayerDragMode::Move;
        m_layerDragOffset = point - m_layerDragStartBounds.topLeft();
        m_previewLabel->setCursor(Qt::ClosedHandCursor);
    }
    return true;
}

bool HydrocapMainWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_previewLabel) {
        if (event->type() == QEvent::UngrabMouse || event->type() == QEvent::Hide) {
            m_previewLabel->setSnapGuides({});
        } else if (event->type() == QEvent::Resize) {
            m_previewLabel->setSnapGuides({});
            m_lastPreviewFrame.reset();
            syncPreviewDrawingGeometry();
        } else if (event->type() == QEvent::ScreenChangeInternal
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
                   || event->type() == QEvent::DevicePixelRatioChange
#endif
        ) {
            m_lastPreviewFrame.reset();
            m_previewLabel->update();
            if (m_previewDrawing) {
                m_previewDrawing->update();
            }
        } else if (handlePreviewPointer(event)) {
            return true;
        }
    }
    if (m_annotationActive
        && (watched == m_annotation.get() || watched == m_annotationToolbar)) {
        switch (event->type()) {
        case QEvent::Show:
        case QEvent::WindowActivate:
            // 画布或绘制工具栏一旦被激活，Windows 会把它抬到最前；
            // 这里立刻按“录制工具栏 > 绘制工具栏 > 画布”重新排一次。
            raiseOverlayStack();
            break;
        default:
            break;
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void HydrocapMainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    syncRegionFrame();
    if (!m_advancedMode) {
        return;
    }
    syncPreviewDrawingToolbar();
    schedulePreviewRefresh();
}

void HydrocapMainWindow::hideEvent(QHideEvent* event)
{
    m_previewRefreshTimer->stop();
    ++m_previewRevision;
    m_lastPreviewFrame.reset();
    m_previewVisible = false;
    m_previewBoxDrag.reset();
    m_groupDrag.reset();
    if (m_previewDrawingToolbar) {
        m_previewDrawingToolbar->hide();
    }
    if (!m_editingSources) {
        stopPreviewCamera();
    }
    stopPreviewCapture();
    if (m_quickCaptureBar != nullptr) {
        m_quickCaptureBar->hide();
    }
    if (m_independentScreenshot && m_independentScreenshot->isVisible()) {
        m_independentScreenshot->reject();
    }
    QMainWindow::hideEvent(event);
    syncRegionFrame();
}

void HydrocapMainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);
    if (event != nullptr && event->type() == QEvent::WindowStateChange) {
        if (isMinimized()) {
            if (m_quickCaptureBar != nullptr) {
                m_quickCaptureBar->hide();
            }
            if (m_independentScreenshot && m_independentScreenshot->isVisible()) {
                m_independentScreenshot->reject();
            }
        }
        syncRegionFrame();
    }
}

HydrocapCameraOptions HydrocapMainWindow::cameraSourceOptions(const SourceLayer& layer) const
{
    const auto config = sourceLayerConfig(layer);
    HydrocapCameraOptions options;
    options.corner = static_cast<HydrocapCameraCorner>(
        std::clamp(config.value(QStringLiteral("corner")).toInt(), 0, 3));
    options.scale = std::clamp(config.value(QStringLiteral("scale")).toDouble(0.22), 0.05, 0.8);
    options.margin = std::clamp(config.value(QStringLiteral("margin")).toDouble(0.02), 0.0, 0.2);
    options.mirror = config.value(QStringLiteral("mirror")).toBool(true);
    options.hasCustomRect = config.value(QStringLiteral("custom")).toBool();
    options.rectX = config.value(QStringLiteral("x")).toDouble();
    options.rectY = config.value(QStringLiteral("y")).toDouble();
    options.rectWidth = config.value(QStringLiteral("width")).toDouble(0.3);
    options.crop = loadAppearance(config.value(QStringLiteral("captureAppearance")).toObject()).crop;
    options.captureFormat = config.value(QStringLiteral("captureFormat")).toString();
    return options;
}

bool HydrocapMainWindow::applyCameraLayerPlacement(qsizetype index, const QRectF& bounds,
                                                   const QRectF& canvas)
{
    auto& layer = m_sourceLayers[index];
    auto options = cameraSourceOptions(layer);
    if (!applyCameraPlacement(options, bounds, canvas)) {
        return false;
    }
    auto config = sourceLayerConfig(layer);
    config.insert(QStringLiteral("custom"), true);
    config.insert(QStringLiteral("x"), options.rectX);
    config.insert(QStringLiteral("y"), options.rectY);
    config.insert(QStringLiteral("width"), options.rectWidth);
    layer.value = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
    for (auto& camera : m_extraCameras) {
        if (camera.layer == index) {
            camera.options = options;
            camera.overlay->setOptions(options);
            break;
        }
    }
    m_previewLabel->setCameraLayerOptions(index, options);
    return true;
}

void HydrocapMainWindow::syncCameraSources(bool fullSources) const
{
    std::vector<ExtraCamera> previousExtras = std::move(m_extraCameras);
    m_extraCameras.clear();
    if (fullSources) {
        for (qsizetype index = 0; index < m_sourceLayers.size(); ++index) {
            const auto& layer = m_sourceLayers[index];
            if (layer.kind != SourceKind::Camera || layer.hidden) {
                continue;
            }
            const QJsonObject extra = sourceLayerConfig(layer);
            ExtraCamera camera;
            camera.layer = index;
            camera.deviceId = extra.value(QStringLiteral("deviceId")).toString();
            camera.options = cameraSourceOptions(layer);
            for (ExtraCamera& old : previousExtras) {
                if (old.layer == index && old.deviceId == camera.deviceId
                    && old.overlay != nullptr) {
                    // 处理器链可能因为开始录制/参数变化重建，已经跑起来的摄像头要沿用，
                    // 否则重建后新对象没人 start，画面就黑了。
                    camera.overlay = std::move(old.overlay);
                    camera.overlay->setOptions(camera.options);
                    break;
                }
            }
            if (camera.overlay == nullptr) {
                camera.overlay = std::make_shared<HydrocapCameraOverlay>();
                camera.overlay->setOptions(camera.options);
            }
            m_extraCameras.push_back(std::move(camera));
        }
    }
    for (ExtraCamera& old : previousExtras) {
        if (old.overlay != nullptr) {
            old.overlay->stop();
        }
    }
}

bool HydrocapMainWindow::startCameraSources(bool primary)
{
    const auto deviceKey = [](const QString& id) {
        return id.isEmpty() ? QString::fromUtf8(QMediaDevices::defaultVideoInput().id()) : id;
    };
    auto previous = std::exchange(m_cameraCaptures, {});
    const bool primaryRunning = primary && m_camera && m_camera->running();
    const auto primaryKey = primaryRunning ? deviceKey(m_cameraDeviceId) : QString();
    bool allStarted = true;
    for (const auto& camera : m_extraCameras) {
        const QString key = deviceKey(camera.deviceId);
        auto* capture = primaryRunning && key == primaryKey ? m_camera.get() : nullptr;
        if (!capture) {
            auto existing = m_cameraCaptures.find(key);
            if (existing == m_cameraCaptures.end()) {
                auto owner = previous.take(key);
                if (!owner) {
                    owner = std::make_shared<HydrocapCameraOverlay>();
                }
                if (!owner->running() || owner->requestedCaptureFormat() != camera.options.captureFormat) {
                    HydrocapCameraOptions options;
                    options.mirror = false;
                    options.captureFormat = camera.options.captureFormat;
                    (void)owner->start(camera.deviceId.toStdString(), options);
                }
                existing = m_cameraCaptures.insert(key, std::move(owner));
            }
            capture = existing.value().get();
        }
        if (!capture->running()) {
            allStarted = false;
            continue;
        }
        if (!camera.overlay->running() || camera.overlay->captureSource() != capture) {
            camera.overlay->shareCapture(*capture);
        }
    }
    for (const auto& capture : previous) {
        capture->stop();
    }
    return allStarted;
}

void HydrocapMainWindow::refreshPreviewCamera()
{
    const bool primaryVisible = m_cameraEnabled && !sourceHidden(SourceKind::Camera);
    if (primaryVisible && !m_previewCameraAttempted) {
        m_previewCameraAttempted = true;
        ensureCameraOverlay();
        const auto opened = m_camera->start(m_cameraDeviceId.toStdString(), m_cameraOptions);
        m_previewCameraActive = opened.ok();
        if (!opened.ok()) {
            setHint(tr("摄像头预览不可用，请检查摄像头连接和访问权限。"));
        }
    }
    if (m_previewCameraActive && (!primaryVisible || !m_camera->running())) {
        m_camera->stop();
        m_previewCameraActive = false;
        m_previewLabel->setCameraFrame({}, m_cameraOptions);
    } else if (m_previewCameraActive) {
        m_previewLabel->setCameraFrame(m_camera->latestPreviewImage(), m_cameraOptions);
    }

    if (m_previewCameraSourcesDirty) {
        syncCameraSources(true);
        if (!startCameraSources(primaryVisible && m_previewCameraActive)) {
            setHint(tr("部分摄像头预览不可用，请检查设备连接和访问权限。"));
        }
        m_previewCameraSourcesDirty = false;
    }
    QHash<qsizetype, PreviewCanvas::CameraFrame> frames;
    for (const auto& camera : m_extraCameras) {
        if (camera.overlay->running()) {
            const auto image = camera.overlay->latestPreviewImage();
            if (!image.isNull()) {
                frames.insert(camera.layer, {image, camera.options});
            }
        }
    }
    m_previewLabel->setCameraFrames(std::move(frames));
}

void HydrocapMainWindow::stopPreviewCamera()
{
    if (m_prepareInFlight || m_countdownTimer.isActive()
        || m_controller->isBusy() || m_recordingWindowStateEntered) {
        return;
    }
    if (m_previewCameraActive) {
        m_camera->stop();
        m_previewLabel->setCameraFrame({}, m_cameraOptions);
    }
    m_previewCameraActive = false;
    m_previewCameraAttempted = false;
    stopExtraCameraSources();
}

void HydrocapMainWindow::stopExtraCameraSources()
{
    for (const auto& camera : m_extraCameras) {
        camera.overlay->stop();
    }
    for (const auto& capture : m_cameraCaptures) {
        capture->stop();
    }
    m_cameraCaptures.clear();
    m_previewLabel->setCameraFrames({});
    m_previewCameraSourcesDirty = true;
}

void HydrocapMainWindow::migrateLegacySourceRows()
{
    if (!(m_advancedMode || m_inheritFullSources)) {
        return;
    }
    migrateCameraSource();
    // Keep the existing order token of each legacy row when converting its saved settings.
    for (const auto kind : {SourceKind::Microphone, SourceKind::SystemAudio,
                            SourceKind::Cursor, SourceKind::Click}) {
        if (!sourceBaseEnabled(kind)) {
            continue;
        }
        auto layer = makeExtraSource(kind);
        layer.name = sourceDefaultName(kind);
        layer.hidden = sourceHidden(kind);
        layer.locked = sourceLocked(kind);
        const auto index = m_sourceLayers.size();
        auto specs = sourceSpecs();
        m_sourceLayers.append(std::move(layer));
        const auto current = std::find_if(specs.begin(), specs.end(), [kind](const SourceSpec& item) {
            return item.kind == kind && item.layer < 0;
        });
        if (current != specs.end()) {
            current->layer = index;
        } else {
            specs.append({kind, index});
        }
        m_sourceOrder = std::move(specs);
    }
    const QSignalBlocker audio(m_audioModeCombo);
    const QSignalBlocker cursor(m_cursorCheck);
    const QSignalBlocker click(m_clickHighlightCheck);
    m_audioModeCombo->setCurrentIndex(m_audioModeCombo->findData(static_cast<int>(HydrocapAudioMode::None)));
    m_cursorCheck->setChecked(false);
    m_clickHighlightCheck->setChecked(false);
}

void HydrocapMainWindow::migrateCameraSource()
{
    if (!(m_advancedMode || m_inheritFullSources) || !m_cameraEnabled) {
        return;
    }
    auto layer = makeExtraSource(SourceKind::Camera);
    auto config = sourceLayerConfig(layer);
    config.insert(QStringLiteral("corner"), static_cast<int>(m_cameraOptions.corner));
    config.insert(QStringLiteral("custom"), m_cameraOptions.hasCustomRect);
    config.insert(QStringLiteral("x"), m_cameraOptions.rectX);
    config.insert(QStringLiteral("y"), m_cameraOptions.rectY);
    config.insert(QStringLiteral("width"), m_cameraOptions.rectWidth);
    layer.value = QString::fromUtf8(QJsonDocument(config).toJson(QJsonDocument::Compact));
    layer.hidden = sourceHidden(SourceKind::Camera);
    layer.locked = sourceLocked(SourceKind::Camera);
    const auto index = m_sourceLayers.size();
    const auto specs = sourceSpecs();
    m_sourceLayers.append(std::move(layer));
    if (m_sourceOrder.isEmpty()) {
        m_sourceOrder = specs;
    }
    for (auto& spec : m_sourceOrder) {
        if (spec.kind == SourceKind::Camera && spec.layer < 0) {
            spec.layer = index;
        }
    }
    m_cameraEnabled = false;
    m_previewCameraSourcesDirty = true;
}

void HydrocapMainWindow::ensureCameraOverlay()
{
    if (!m_cameraEnabled) {
        return;
    }
    if (m_camera == nullptr) {
        m_camera = std::make_shared<HydrocapCameraOverlay>();
        connect(m_camera.get(), &HydrocapCameraOverlay::errorOccurred, this,
                [this](const QString& message) {
                    if (!m_cameraEnabled) {
                        return;
                    }
                    syncPipWindow();
                    if (m_recordingWindowStateEntered) {
                        // 录制已经进入正式状态：这里只提示，不打断录制，也不调用 stopRecording()。
                        setHint(tr("摄像头画中画不可用：%1。本次录制将继续，但输出画面不包含摄像头图像。")
                                    .arg(message));
                    } else {
                        setHint(tr("摄像头画中画不可用：%1").arg(message));
                    }
                });
    }
    m_camera->setOptions(m_cameraOptions);
}

bool HydrocapMainWindow::startCameraOverlay()
{
    const bool fullSources = !m_hotkeyOverrideActive && (m_advancedMode || m_inheritFullSources);
    const bool primary = m_cameraEnabled && (!fullSources || !sourceHidden(SourceKind::Camera));
    if (!primary && !fullSources) {
        stopCameraOverlay();
        return true;
    }
    if (primary) {
        ensureCameraOverlay();
    }
    refreshScreenSources(fullSources && !m_hotkeyOverrideActive);
    // 额外的摄像头覆盖层由 makeConfig() 按图层创建并挂进处理器链；
    // 这里先调用一次，保证录制开始前它们已经存在。
    (void)makeConfig();
    if (!primary && m_extraCameras.empty()) {
        stopPreviewCamera();
        return true;
    }
    m_previewCameraActive = false;
    m_previewCameraAttempted = false;
    m_previewLabel->setCameraFrames({});
    if (primary) {
        m_previewLabel->setCameraFrame({}, m_cameraOptions);
        // 摄像头已经在跑（设置页的预览开过）时下面会直接返回，所以预览窗口必须在这之前同步：
        // 它该出现和收起的时机是"录制开始/结束"，跟摄像头设备的生命周期不是一回事。
        syncPipWindow();
        if (!m_camera->running()) {
            const HydrocapStatus status =
                m_camera->start(m_cameraDeviceId.toStdString(), m_cameraOptions);
            if (failed(status)) {
                return false;
            }
        }

        // 准备阶段必须等第一帧：设备打开了但一帧都没出，录制开始后画中画就是黑的。
        // 等待期间只处理必要的 Qt 事件，不接受用户输入；取帧与 RGB 转换在采集线程，
        // 主线程只收成品 QImage，所以这里不会像旧实现那样把倒计时拖慢。
        QElapsedTimer clock;
        clock.start();
        constexpr int kFirstFrameTimeoutMs = 3000;
        bool ready = false;
        while (clock.elapsed() < kFirstFrameTimeoutMs) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 20);
            if (!m_camera->lastError().isEmpty()) {
                m_camera->stop();
                syncPipWindow();
                return false;
            }
            if (!m_camera->latestPreviewImage().isNull()) {
                syncPipWindow();
                ready = true;
                break;
            }
            QThread::msleep(10);
        }
        if (!ready) {
            m_camera->stop();
            syncPipWindow();
            return false;
        }
    }

    // 额外摄像头同样必须等到第一帧，否则录制里就是一块黑画面。
    if (!startCameraSources(primary)) {
        stopCameraOverlay();
        return false;
    }
    for (const ExtraCamera& extra : m_extraCameras) {
        if (extra.overlay == nullptr) {
            continue;
        }
        QElapsedTimer clock;
        clock.start();
        constexpr int kFirstFrameTimeoutMs = 3000;
        bool ready = false;
        while (clock.elapsed() < kFirstFrameTimeoutMs) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 20);
            if (!extra.overlay->lastError().isEmpty()) {
                extra.overlay->stop();
                stopCameraOverlay();
                return false;
            }
            if (!extra.overlay->latestPreviewImage().isNull()) {
                ready = true;
                break;
            }
            QThread::msleep(10);
        }
        if (!ready) {
            extra.overlay->stop();
            stopCameraOverlay();
            return false;
        }
    }
    return true;
}

void HydrocapMainWindow::stopCameraOverlay()
{
    stopScreenSources();
    m_previewCameraActive = false;
    m_previewCameraAttempted = false;
    m_previewLabel->setCameraFrame({}, m_cameraOptions);
    if (m_camera != nullptr) {
        m_camera->stop();
    }
    stopExtraCameraSources();
    // 预览只是"录制时看一眼"，录制结束就收起来，免得留在屏幕上挡东西。
    if (m_pipWindow != nullptr) {
        m_pipWindow->hide();
    }
}

void HydrocapMainWindow::syncPipWindow()
{
    const bool wanted = !m_previewCameraActive && m_cameraPreview && m_cameraEnabled && m_camera != nullptr
                        && m_camera->running();
    if (!wanted) {
        if (m_pipWindow != nullptr) {
            m_pipWindow->hide();
        }
        return;
    }

    if (m_pipWindow == nullptr) {
        // 不挂父窗口：录制时主窗口会被收起（最小化到托盘），Qt 会连带把同一父窗口下的
        // Tool 窗口一起隐藏，于是"屏幕上显示画中画"永远看不到。生命周期自己管。
        m_pipWindow = new HydrocapPipWindow(nullptr);
        m_pipWindow->setImageProvider([this] {
            return m_camera == nullptr ? QImage{} : m_camera->latestImage();
        });
        connect(m_pipWindow, &HydrocapPipWindow::geometryEdited, this,
                &HydrocapMainWindow::onPipGeometryEdited);
        connect(m_pipWindow, &HydrocapPipWindow::clickThroughChanged, this, [this](bool enabled) {
            m_cameraClickThrough = enabled;
            m_cameraOptions.hasCustomRect = true;
            m_camera->setOptions(m_cameraOptions);
            (void)persistSettings();
        });
        connect(m_pipWindow, &HydrocapPipWindow::hideRequested, this, [this] {
            if (m_pipWindow != nullptr) {
                m_pipWindow->hide();
            }
            setHint(tr("画中画预览已隐藏。在设置里重新勾选“录制时显示画中画”可以再打开。"));
        });
    }

    // 位置：上次拖到哪就放回哪；没拖过则按角落与比例摆一次，之后用户拖它就变成自定义。
    const QRect frame = countdownTargetRect();
    if (m_cameraOptions.hasCustomRect) {
        m_pipWindow->applyNormalizedRect(
            frame, QRectF(m_cameraOptions.rectX, m_cameraOptions.rectY, m_cameraOptions.rectWidth,
                          0.0));
    } else {
        const QImage image = m_camera->latestPreviewImage();
        const HydrocapCameraRect box = computeCameraRect(
            std::max(1, frame.width()), std::max(1, frame.height()),
            image.isNull() ? 16 : image.width(), image.isNull() ? 9 : image.height(),
            m_cameraOptions);
        m_pipWindow->setGeometry(frame.x() + box.x, frame.y() + box.y, std::max(64, box.width),
                                 std::max(36, box.height));
    }
    m_pipWindow->setClickThrough(m_cameraClickThrough);
    m_pipWindow->show();
    m_pipWindow->raise();
}

void HydrocapMainWindow::onPipGeometryEdited()
{
    if (m_pipWindow == nullptr || m_camera == nullptr) {
        return;
    }
    const QRect frame = countdownTargetRect();
    const QRectF rect = m_pipWindow->normalizedRect(frame);
    if (!applyCameraPlacement(m_cameraOptions, rect, QRectF(0, 0, 1, 1))) {
        return;
    }
    m_camera->setOptions(m_cameraOptions);
}

void HydrocapMainWindow::takeScreenshot()
{
    if (m_screenshotInFlight) {
        setHint(tr("正在保存上一张截图，请稍候…"));
        return;
    }

    const QString directory = outputDirectory();
    if (directory.isEmpty() || !QDir().mkpath(directory)) {
        showErrorNotice(m_floatingBar && m_floatingBar->isVisible()
                            ? static_cast<QWidget*>(m_floatingBar) : this,
                        tr("截图失败"),
                        tr("无法创建保存目录：%1").arg(QDir::toNativeSeparators(directory)));
        return;
    }

    setHint(tr("正在截图…"));

    // 录制中优先取链路上的最近一帧：不新建采集源、不碰视频处理线程。
    // 没在录制时才退回一次性抓帧，而且同样放到后台线程里做。
    const bool useTap = m_frameTap != nullptr
                        && m_controller->isBusy() && !m_countdownTimer.isActive();
    auto tap = m_frameTap;
    runtime::HydrocapRuntime* runtime = &m_runtime;
    const config::HydrocapVideoTrackConfig video = currentVideoTrack();
    const auto previewFrame = !useTap && video.captureBackend == config::HydrocapCaptureBackend::Dxgi
            && m_previewTap ? m_previewTap->latest() : std::nullopt;
    if (!useTap && !previewFrame) {
        stopPreviewCapture();
    }

    if (m_screenshotWatcher == nullptr) {
        m_screenshotWatcher = new QFutureWatcher<ScreenshotOutcome>(this);
        connect(m_screenshotWatcher, &QFutureWatcher<ScreenshotOutcome>::finished, this,
                &HydrocapMainWindow::onScreenshotFinished);
    }

    m_screenshotInFlight = true;
    m_screenshotWatcher->setFuture(QtConcurrent::run(
        [tap, useTap, previewFrame, runtime, video, directory]() -> ScreenshotOutcome {
            HydrocapGrabbedFrame grabbed;
            if (useTap) {
                if (tap == nullptr) {
                    return {QString{}, QStringLiteral("录制画面取样点不可用")};
                }
                std::optional<media::HydrocapVideoFrame> frame;
                // 刚开始录制时链路里可能还没有第一帧，短暂等待，避免用户点得太早直接失败。
                for (int attempt = 0; attempt < 100 && !frame.has_value(); ++attempt) {
                    frame = tap->latest();
                    if (!frame.has_value()) {
                        QThread::msleep(20);
                    }
                }
                if (!frame.has_value()) {
                    return {QString{}, QStringLiteral("录制画面尚未就绪")};
                }
                grabbed = frameToImage(*frame);
            } else if (previewFrame) {
                grabbed = frameToImage(*previewFrame);
            } else {
                grabbed = grabScreenshotFrame(*runtime, video);
            }
            if (!grabbed.error.isEmpty()) {
                return {QString{}, grabbed.error};
            }
            const QString path = defaultScreenshotPath(directory);
            const QString error = saveFrameAsPng(grabbed.image, path);
            return {path, error};
        }));
}

void HydrocapMainWindow::onScreenshotFinished()
{
    m_screenshotInFlight = false;
    if (m_screenshotWatcher == nullptr) {
        return;
    }
    const ScreenshotOutcome outcome = m_screenshotWatcher->result();
    if (!outcome.error.isEmpty()) {
        setHint(QString());
        showErrorNotice(m_floatingBar && m_floatingBar->isVisible()
                            ? static_cast<QWidget*>(m_floatingBar) : this,
                        tr("截图失败"), outcome.error);
        return;
    }
    setHint(tr("截图已保存：%1").arg(QDir::toNativeSeparators(outcome.path)));
}

void HydrocapMainWindow::toggleAnnotation(bool enabled)
{
    if (enabled) {
        if (m_annotation == nullptr) {
            m_annotation = std::make_shared<HydrocapAnnotationOverlay>();
            m_annotation->installEventFilter(this);
            m_annotation->setTool(m_annotationTool);
            m_annotation->setColor(m_annotationColor);
            m_annotation->setWidthPixels(m_annotationWidth);
            connect(m_annotation.get(), &HydrocapAnnotationOverlay::closeRequested, this, [this] {
                if (m_floatingBar != nullptr) {
                    m_floatingBar->setAnnotationActive(false);
                }
                toggleAnnotation(false);
            });
            connect(m_annotation.get(), &HydrocapAnnotationOverlay::strokesChanged, this,
                    [this] { syncAnnotationToolbar(); });
        }
        if (m_annotationToolbar == nullptr) {
            // 绘制工具必须是独立顶层窗口：它要能像录制工具一样用原生 startSystemMove()
            // 拖动，不能挂到全屏画布下面当子控件。层次由 raiseOverlayStack() 统一维护：
            // 录制工具在最上、绘制工具居中、画布在最下。
            m_annotationToolbar = new HydrocapAnnotationToolbar(nullptr);
            m_annotationToolbar->installEventFilter(this);
            connect(m_annotationToolbar, &HydrocapAnnotationToolbar::toolChanged, this,
                    [this](HydrocapAnnotationTool tool) {
                        m_annotationTool = tool;
                        if (m_annotation != nullptr) {
                            m_annotation->setTool(tool);
                        }
                    });
            connect(m_annotationToolbar, &HydrocapAnnotationToolbar::colorChanged, this,
                    [this](const QColor& color) {
                        m_annotationColor = color;
                        if (m_annotation != nullptr) {
                            m_annotation->setColor(color);
                        }
                    });
            connect(m_annotationToolbar, &HydrocapAnnotationToolbar::widthChanged, this,
                    [this](int width) {
                        m_annotationWidth = std::clamp(width, 1, 40);
                        if (m_annotation != nullptr) {
                            m_annotation->setWidthPixels(m_annotationWidth);
                        }
                    });
            connect(m_annotationToolbar, &HydrocapAnnotationToolbar::undoRequested, this, [this] {
                if (m_annotation == nullptr) {
                    return;
                }
                m_annotation->undo();
                syncAnnotationToolbar();
            });
            connect(m_annotationToolbar, &HydrocapAnnotationToolbar::clearRequested, this, [this] {
                if (m_annotation == nullptr) {
                    return;
                }
                m_annotation->clear();
                syncAnnotationToolbar();
            });
            connect(m_annotationToolbar, &HydrocapAnnotationToolbar::closeRequested, this, [this] {
                if (m_floatingBar != nullptr) {
                    m_floatingBar->setAnnotationActive(false);
                }
                toggleAnnotation(false);
            });
        }
        if (m_annotation == nullptr) {
            return;
        }

        m_annotationActive = true;
        m_annotation->begin();
        syncAnnotationToolbar();
        // 先在隐藏状态摆好覆盖层与工具条，再一起显示，避免工具条在 (0,0) 闪一下。
        placeAnnotationWindows();
        m_annotation->show();
        m_annotation->raise();
        m_annotation->activateWindow();
        m_annotationToolbar->show();
        applyWindowBand(m_annotationToolbar, m_floatingBarHighBand);
        m_annotationToolbar->raise();
        if (m_floatingBar != nullptr) {
            m_floatingBar->raise();
        }
        raiseOverlayStack();

        if (m_annotationFollowTimer != nullptr) {
            if (m_captureMode == CaptureMode::Window) {
                m_annotationFollowTimer->start();
            } else {
                m_annotationFollowTimer->stop();
            }
        }
        if (m_floatingBar != nullptr) {
            m_floatingBar->setAnnotationActive(true);
        }
        setHint(tr("标注已启用：可直接在画面上绘制；按 Esc 或悬浮条「画笔」按钮退出。"));
        return;
    }

    m_annotationActive = false;
    if (m_annotationFollowTimer != nullptr) {
        m_annotationFollowTimer->stop();
    }
    if (m_annotation != nullptr) {
        m_annotation->end();
        m_annotation->hide();
    }
    if (m_annotationToolbar != nullptr) {
        m_annotationToolbar->hide();
    }
    if (m_floatingBar != nullptr) {
        m_floatingBar->setAnnotationActive(false);
    }
}

void HydrocapMainWindow::raiseOverlayStack()
{
#ifdef _WIN32
    if (!m_annotationActive || m_annotation == nullptr || !m_annotation->isVisible()) {
        return;
    }
    auto bringToFront = [](QWidget* widget) {
        if (widget == nullptr || !widget->isVisible()) {
            return;
        }
        // 这几个窗口都是独立的原生置顶窗口。Qt 的 raise() 只调整 Qt 记录的层次，
        // 覆盖层被点击激活后仍会跑到最前；这里用 Win32 明确排一次 z 序。
        SetWindowPos(reinterpret_cast<HWND>(widget->winId()), HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    };
    // 从下往上抬：画布 → 绘制工具 → 录制工具，最后一次 SetWindowPos 在最上面。
    bringToFront(m_annotation.get());
    bringToFront(m_annotationToolbar);
    bringToFront(m_floatingBar);
#endif
}

void HydrocapMainWindow::placeAnnotationWindows()
{
    if (m_annotation == nullptr || m_annotationToolbar == nullptr) {
        return;
    }
    QRect target = countdownTargetRect();
    if (target.width() < 32 || target.height() < 32) {
        if (QScreen* screen = QGuiApplication::screenAt(QCursor::pos())) {
            target = screen->availableGeometry();
        }
    }
    if (target.width() < 32 || target.height() < 32) {
        return;
    }
    if (m_annotation->geometry() != target) {
        m_annotation->setGeometry(target);
    }

    // 绘制工具是独立顶层窗口，位置用屏幕坐标。只在首次显示时摆到顶部居中，
    // 之后窗口跟随/用户拖动都保留用户自己的位置。
    const bool firstShow = !m_annotationToolbar->isVisible();
    if (firstShow) {
        m_annotationToolbar->adjustSize();
        const int x = target.left()
                      + std::max(8, (target.width() - m_annotationToolbar->width()) / 2);
        int y = target.top() + 10;
        // 录制工具也在目标顶部居中：绘制工具让到它下面，避免两者叠在一起。
        if (m_floatingBar != nullptr && m_floatingBar->isVisible()) {
            y = std::max(y, m_floatingBar->frameGeometry().bottom() + 8);
        }
        y = std::min(y, target.bottom() - m_annotationToolbar->height());
        m_annotationToolbar->move(x, y);
    }
    if (m_annotationActive && firstShow) {
        raiseOverlayStack();
    }
}

void HydrocapMainWindow::syncAnnotationToolbar()
{
    if (m_annotationToolbar == nullptr || m_annotation == nullptr) {
        return;
    }
    m_annotationToolbar->setTool(m_annotationTool);
    m_annotationToolbar->setColor(m_annotationColor);
    m_annotationToolbar->setWidthPixels(m_annotationWidth);
    m_annotationToolbar->setCanUndo(m_annotation->strokeCount() > 0);
    m_annotationToolbar->setCanClear(m_annotation->hasStrokes());
}

void HydrocapMainWindow::syncCaptureWindowBand()
{
    // window band 属于各自的原生顶层窗口：截图编辑器的工具栏虽是其子控件，但会随
    // 整个顶层窗口一起显示在任务栏上方。这里只处理当前承载这些界面的顶层窗口。
    for (QWidget* widget : {static_cast<QWidget*>(m_floatingBar),
                            static_cast<QWidget*>(m_quickCaptureBar.get()),
                            static_cast<QWidget*>(m_independentScreenshot.get()),
                            static_cast<QWidget*>(m_annotationToolbar)}) {
        if (widget != nullptr && widget->isVisible()) {
            applyWindowBand(widget, m_floatingBarHighBand);
        }
    }
    for (const auto& pin : m_screenshotPins) {
        if (pin && pin->isVisible()) {
            applyWindowBand(pin.data(), m_floatingBarHighBand);
        }
    }
    if (m_regionFrameOverlay != nullptr) {
        m_regionFrameOverlay->setHighBandEnabled(m_floatingBarHighBand);
    }
}

void HydrocapMainWindow::onPrimaryButtonClicked()
{
    if (m_startButton->property("stopMode").toBool()) {
        stopRecording();
        return;
    }
    startRecording();
}

bool HydrocapMainWindow::registerCaptureShortcuts(const QString& screenshot, const QString& recording,
                                               const QString& inputActivity, bool initial)
{
    if (!initial && screenshot == m_screenshotShortcut && recording == m_recordingShortcut
        && inputActivity == m_inputActivityShortcut) {
        return true;
    }
    const auto screenshotKey = parseCaptureHotkey(screenshot);
    const auto recordingKey = parseCaptureHotkey(recording);
    const auto privacyKey = parseCaptureHotkey(inputActivity);
    const auto duplicate = [](const CaptureHotkey& a, const CaptureHotkey& b) {
        return a.key && a == b;
    };
    if (!screenshotKey || !recordingKey || !privacyKey || duplicate(*screenshotKey, *recordingKey)
        || duplicate(*screenshotKey, *privacyKey) || duplicate(*recordingKey, *privacyKey)) {
        return false;
    }
    const auto window = QGuiApplication::platformName() == QStringLiteral("windows")
        ? reinterpret_cast<HWND>(winId()) : nullptr;
    if (window) {
        UnregisterHotKey(window, kScreenshotHotkey);
        UnregisterHotKey(window, kRecordingHotkey);
    }
    const bool screenshotOk = registerCaptureHotkey(window, kScreenshotHotkey, screenshot);
    const bool recordingOk = (recording.isEmpty() || recording != screenshot)
        && registerCaptureHotkey(window, kRecordingHotkey, recording);
    if (!initial && (!screenshotOk || !recordingOk)) {
        if (window) {
            UnregisterHotKey(window, kScreenshotHotkey);
            UnregisterHotKey(window, kRecordingHotkey);
            registerCaptureHotkey(window, kScreenshotHotkey, m_screenshotShortcut);
            registerCaptureHotkey(window, kRecordingHotkey, m_recordingShortcut);
        }
        return false;
    }
    m_screenshotShortcut = screenshot;
    m_recordingShortcut = recording;
    m_inputActivityShortcut = inputActivity;
    return screenshotOk && recordingOk;
}

bool HydrocapMainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
    if (eventType == "windows_generic_MSG") {
        const auto* msg = static_cast<MSG*>(message);
        if (msg->message == WM_HOTKEY
            && (msg->wParam == kScreenshotHotkey || msg->wParam == kRecordingHotkey)) {
            const bool recording = msg->wParam == kRecordingHotkey;
            QTimer::singleShot(0, this, [this, recording] {
                if (!QApplication::activeModalWidget()) {
                    showQuickCaptureBar(recording);
                }
            });
            *result = 0;
            return true;
        }
    }
    return QMainWindow::nativeEvent(eventType, message, result);
}

void HydrocapMainWindow::showQuickCaptureBar(bool recording)
{
    if (!recording) {
        showIndependentScreenshot();
        return;
    }
    if (m_independentScreenshot) {
        m_independentScreenshot->close();
    }
    if (!m_quickCaptureBar) {
        m_quickCaptureBar = std::make_unique<HydrocapFloatingSurface>(
            nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        auto* bar = m_quickCaptureBar.get();
        bar->setAttribute(Qt::WA_ShowWithoutActivating);
        bar->setObjectName(QStringLiteral("quickRecordingBar"));
        bar->setAccessibleName(tr("录屏工具栏"));
        auto* row = new QHBoxLayout(bar);
        HydrocapFloatingSurface::configureRow(row);
        const auto makeButton = [bar](const char* name, HydrocapIcon glyph, const QString& label) {
            auto* button = new HydrocapIconButton(
                bar, HydrocapFloatingSurface::kButtonSize, HydrocapFloatingSurface::kGlyphSize);
            button->setObjectName(QString::fromLatin1(name));
            button->setIcon(icon(glyph, HydrocapFloatingSurface::iconColor()));
            button->setToolTip(label);
            button->setAccessibleName(label);
            return button;
        };
        auto* full = makeButton("quickFullScreen", HydrocapIcon::Monitor, tr("全屏录制"));
        auto* region = makeButton("quickRegion", HydrocapIcon::Crop, tr("区域录制"));
        auto* window = makeButton("quickWindow", HydrocapIcon::AppWindow, tr("窗口录制"));
        auto* current = makeButton("quickCurrentConfig", HydrocapIcon::Settings,
                                   tr("使用当前配置录制"));
        row->addWidget(new HydrocapSegmentedButtons(
            bar, {full, region, window, current}, HydrocapSegmentedButtons::Mode::Exclusive));
        auto* quickAudio = makeButton("quickAudioMode", HydrocapIcon::Volume, tr("切换音频模式"));
        auto* quickClick = makeButton("quickClickHighlight", HydrocapIcon::Cursor, tr("点击高亮光圈"));
        quickClick->setCheckable(true);
        row->addWidget(quickAudio);
        row->addWidget(quickClick);
        auto* capture = makeButton("quickCapture", HydrocapIcon::Record, tr("开始录制"));
        auto* close = makeButton("quickClose", HydrocapIcon::Close, tr("关闭工具栏"));
        row->addWidget(capture);
        row->addWidget(close);
        connect(quickAudio, &QPushButton::clicked, bar, [this] {
            if (m_audioModeCombo != nullptr && m_audioModeCombo->count() > 0) {
                const int next = (m_audioModeCombo->currentIndex() + 1) % m_audioModeCombo->count();
                m_audioModeCombo->setCurrentIndex(next);
                refreshSourceList();
            }
        });
        connect(quickClick, &QPushButton::toggled, bar, [this](bool on) {
            if (m_clickHighlightCheck != nullptr && m_clickHighlightCheck->isChecked() != on) {
                m_clickHighlightCheck->setChecked(on);
                refreshSourceList();
            }
        });
        connect(full, &QPushButton::clicked, bar, [this] {
            const auto screens = QGuiApplication::screens();
            auto* screen = QGuiApplication::screenAt(QCursor::pos());
            if (!screen) {
                screen = QGuiApplication::primaryScreen();
            }
            const int index = screens.indexOf(screen);
            m_hotkeyScreenIndex = index >= 0 ? index : 0;
            m_hotkeyRecordMode = HotkeyRecordMode::Full;
            syncRegionFrame();
        });
        connect(region, &QPushButton::clicked, bar, [this, bar] {
            bar->hide();
            chooseHotkeyRegion();
            showQuickCaptureBar(true);
        });
        connect(window, &QPushButton::clicked, bar, [this, bar] {
            bar->hide();
            chooseHotkeyWindow();
            showQuickCaptureBar(true);
        });
        connect(current, &QPushButton::clicked, bar, [this] {
            m_hotkeyRecordMode = HotkeyRecordMode::CurrentConfig;
            syncRegionFrame();
        });
        connect(capture, &QPushButton::clicked, bar, [this, bar] {
            if (!m_startButton->isEnabled()) {
                showErrorNotice(bar, tr("无法开始录制"), tr("当前正忙，请稍候再试。"));
                return;
            }
            if (m_hotkeyRecordMode != HotkeyRecordMode::CurrentConfig
                && !hotkeyTargetReady(m_hotkeyRecordMode)) {
                showErrorNotice(bar, tr("无法开始录制"), tr("请先框选录制区域或选择录制窗口。"));
                return;
            }
            bar->hide();
            m_hotkeyOverrideActive = m_hotkeyRecordMode != HotkeyRecordMode::CurrentConfig;
            m_quickBarStartPending = true;
            onPrimaryButtonClicked();
            m_quickBarStartPending = false;
        });
        connect(close, &QPushButton::clicked, bar, [this, bar] {
            bar->hide();
            m_hotkeyRecordMode = HotkeyRecordMode::Full;
            m_hotkeyRegion = QRect();
            m_hotkeyWindowId.clear();
            syncRegionFrame();
        });
    }
    auto* bar = m_quickCaptureBar.get();
    auto* full = bar->findChild<QPushButton*>(QStringLiteral("quickFullScreen"));
    auto* region = bar->findChild<QPushButton*>(QStringLiteral("quickRegion"));
    auto* window = bar->findChild<QPushButton*>(QStringLiteral("quickWindow"));
    auto* current = bar->findChild<QPushButton*>(QStringLiteral("quickCurrentConfig"));
    const bool modesEnabled = m_startButton->isEnabled();
    full->setEnabled(modesEnabled && !QGuiApplication::screens().isEmpty());
    region->setEnabled(modesEnabled);
    window->setEnabled(modesEnabled);
    current->setEnabled(modesEnabled);
    (m_hotkeyRecordMode == HotkeyRecordMode::Full ? full
        : m_hotkeyRecordMode == HotkeyRecordMode::Region ? region
        : m_hotkeyRecordMode == HotkeyRecordMode::Window ? window : current)->setChecked(true);
    if (auto* quickAudio = bar->findChild<QPushButton*>(QStringLiteral("quickAudioMode"))) {
        quickAudio->setEnabled(modesEnabled && m_audioModeCombo != nullptr);
        const bool muted = m_audioModeCombo == nullptr || m_audioModeCombo->currentIndex() == 0;
        quickAudio->setIcon(icon(muted ? HydrocapIcon::VolumeMute : HydrocapIcon::Volume,
                                 HydrocapFloatingSurface::iconColor()));
        const QString tip = m_audioModeCombo != nullptr
            ? tr("音频：%1（点击切换）").arg(m_audioModeCombo->currentText())
            : tr("切换音频模式");
        quickAudio->setToolTip(tip);
        quickAudio->setAccessibleName(tip);
    }
    if (auto* quickClick = bar->findChild<QPushButton*>(QStringLiteral("quickClickHighlight"))) {
        quickClick->setEnabled(modesEnabled && m_clickHighlightCheck != nullptr);
        const QSignalBlocker blocker(quickClick);
        quickClick->setChecked(m_clickHighlightCheck != nullptr
                               && m_clickHighlightCheck->isChecked());
    }
    auto* action = bar->findChild<QPushButton*>(QStringLiteral("quickCapture"));
    action->setEnabled(m_startButton->isEnabled());
    action->setIcon(m_startButton->icon());
    action->setToolTip(m_startButton->toolTip());
    action->setAccessibleName(action->toolTip());
    bar->adjustSize();
    auto* screen = QGuiApplication::screenAt(QCursor::pos());
    if (!screen) {
        screen = QGuiApplication::primaryScreen();
    }
    if (screen) {
        const int screenIndex = QGuiApplication::screens().indexOf(screen);
        if (screenIndex >= 0) {
            m_hotkeyScreenIndex = screenIndex;
        }
        const QRect area = screen->availableGeometry();
        bar->move(area.center().x() - bar->width() / 2, area.top() + 24);
    }
    bar->show();
    applyWindowBand(bar, m_floatingBarHighBand);
    if (QGuiApplication::platformName() == QStringLiteral("windows")) {
        SetWindowDisplayAffinity(reinterpret_cast<HWND>(bar->winId()), WDA_EXCLUDEFROMCAPTURE);
    }
    bar->raise();
    syncRegionFrame();
}

void HydrocapMainWindow::showIndependentScreenshot()
{
    if (m_independentScreenshot && m_independentScreenshot->isVisible()) {
        applyWindowBand(m_independentScreenshot.get(), m_floatingBarHighBand);
        m_independentScreenshot->raise();
        m_independentScreenshot->activateWindow();
        syncRegionFrame();
        return;
    }
    if (m_quickCaptureBar) {
        m_quickCaptureBar->hide();
    }
    auto* screen = QGuiApplication::screenAt(QCursor::pos());
    if (!screen) {
        screen = QGuiApplication::primaryScreen();
    }
    if (!screen) {
        return;
    }
    const QImage desktop = screen->grabWindow(0).toImage();
    if (desktop.isNull()) {
        showBlockingErrorNotice(this, tr("截图失败"), tr("无法读取当前屏幕画面。"));
        return;
    }
    m_independentScreenshot = std::make_unique<HydrocapScreenshotEditor>(
        *screen, desktop, outputDirectory(), [this] {
            const HWND window = reinterpret_cast<HWND>(pickCaptureWindow());
            if (!window || !IsWindow(window)) {
                return HydrocapGrabbedFrame{};
            }
            config::HydrocapVideoTrackConfig video;
            video.windowId = windowHandleToString(window);
            video.drawCursor = false;
            // 窗口截图抓的是客户区；在抓帧前记下客户区在屏幕上的逻辑位置，让截图编辑器
            // 的选区落在窗口原来的位置（与录制时窗口模式的目标区域同一口径）。
            QRect screenRect;
            RECT client{};
            POINT origin{};
            if (GetClientRect(window, &client) != FALSE
                && ClientToScreen(window, &origin) != FALSE) {
                const int width = (client.right - client.left) & ~1;
                const int height = (client.bottom - client.top) & ~1;
                if (width > 0 && height > 0) {
                    screenRect = physicalToLogical(
                        QRect(origin.x, origin.y, width, height), screenMaps());
                }
            }
            HydrocapGrabbedFrame grabbed = grabScreenshotFrame(m_runtime, video);
            if (!grabbed.image.isNull()) {
                grabbed.screenRect = screenRect;
            }
            return grabbed;
        }, [this] { return mainTargetRect(); }, [this] {
            // “使用当前配置截图”：沿录制时相同的来源/图层顺序合成一帧，让配置界面里
            // 添加的图片、文字、摄像头、绘图等图层都出现在截图里。录制中优先用链路上的
            // 已完成帧；没在录制时做一次抓帧再按当前配置合成。
            const bool useTap = m_frameTap != nullptr
                                && m_controller->isBusy() && !m_countdownTimer.isActive();
            HydrocapGrabbedFrame grabbed;
            if (useTap) {
                std::optional<media::HydrocapVideoFrame> frame;
                for (int attempt = 0; attempt < 100 && !frame.has_value(); ++attempt) {
                    frame = m_frameTap->latest();
                    if (!frame.has_value()) {
                        QThread::msleep(20);
                    }
                }
                if (!frame.has_value()) {
                    grabbed.error = tr("录制画面尚未就绪");
                } else {
                    grabbed = frameToImage(*frame);
                }
                // 录制链路取样点已是最终合成帧，不能再按图层叠一遍。
                return grabbed;
            } else {
                const config::HydrocapVideoTrackConfig video = currentVideoTrack();
                if (video.captureBackend == config::HydrocapCaptureBackend::Dxgi) {
                    stopPreviewCapture();
                }
                grabbed = grabScreenshotFrame(m_runtime, video);
            }
            if (grabbed.image.isNull()) {
                return grabbed;
            }
            syncPreviewLayers();
            grabbed.image = m_previewLabel->composedImage(grabbed.image);
            return grabbed;
        });
    auto* editor = static_cast<HydrocapScreenshotEditor*>(m_independentScreenshot.get());
    connect(editor, &HydrocapScreenshotEditor::pinRequested, this,
            &HydrocapMainWindow::createScreenshotPin);
    connect(m_independentScreenshot.get(), &QDialog::finished, this,
            [this] { syncRegionFrame(); });
    m_independentScreenshot->show();
    applyWindowBand(m_independentScreenshot.get(), m_floatingBarHighBand);
    m_independentScreenshot->activateWindow();
    syncRegionFrame();
}

void HydrocapMainWindow::createScreenshotPin(const QImage& image, const QRect& screenRect)
{
    if (image.isNull()) {
        return;
    }
    auto* pin = new HydrocapScreenshotPin(image, screenRect, outputDirectory());
    pin->setAttribute(Qt::WA_DeleteOnClose, true);
    m_screenshotPins.append(pin);
    connect(pin, &HydrocapScreenshotPin::closed, this, [this](HydrocapScreenshotPin* closedPin) {
        m_screenshotPins.removeAll(closedPin);
        updateClosePinsAction();
    });
    connect(pin, &QObject::destroyed, this, [this] { updateClosePinsAction(); });
    updateClosePinsAction();
    pin->show();
    applyWindowBand(pin, m_floatingBarHighBand);
    pin->raise();
}

void HydrocapMainWindow::closeAllScreenshotPins()
{
    const auto pins = m_screenshotPins;
    m_screenshotPins.clear();
    for (const auto& pin : pins) {
        if (pin) {
            pin->close();
        }
    }
    updateClosePinsAction();
}

void HydrocapMainWindow::updateClosePinsAction()
{
    m_screenshotPins.erase(
        std::remove_if(m_screenshotPins.begin(), m_screenshotPins.end(),
                       [](const QPointer<HydrocapScreenshotPin>& pin) { return pin.isNull(); }),
        m_screenshotPins.end());
    if (m_closePinsAction != nullptr) {
        m_closePinsAction->setEnabled(!m_screenshotPins.isEmpty());
    }
}

void HydrocapMainWindow::setPrimaryStopMode(bool stop)
{
    m_startButton->setProperty("stopMode", stop);
    const int size = RecordingButton::recordIconSize;
    m_startButton->setIconSize(QSize(size, size));
    m_startButton->setIcon(icon(stop ? HydrocapIcon::RecordStop : HydrocapIcon::Record, QColor(0xdc, 0x26, 0x32)));
    m_startButton->setToolTip(stop ? tr("停止录制") : tr("开始录制"));
    m_startButton->setAccessibleName(m_startButton->toolTip());
}

void HydrocapMainWindow::startPreparing()
{
    // 先把"准备中"画出来，再启动设备：摄像头枚举/协商仍会同步几分钟之一秒到几秒，
    // 但帧转换在采集线程；真正的编码器/封装器准备放到后台线程，窗口不会再被卡住。
    applyState(port::HydrocapSessionState::Preparing);
    // "参数未能保存"这类提示比"正在准备"更重要，已经有内容时不要覆盖它。
    if (m_hintLabel->text().isEmpty()) {
        setHint(tr("正在准备编码器…"));
    }
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

    // 准备阶段就要启动摄像头：录制开始时如果设备还没出帧，画中画会先空着一段。
    // 取帧与 RGB 转换都在 HydrocapCameraOverlay 的采集线程里完成，主线程只接收成品
    // QImage，所以随后的准备和倒计时不会被逐帧转换阻塞。
    if (!startCameraOverlay()) {
        const QString detail = m_camera != nullptr ? m_camera->lastError() : QString();
        stopCameraOverlay();
        if (m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        applyState(port::HydrocapSessionState::Idle);
        setHint(tr("摄像头画中画启动失败，本次录制未开始。"));
        m_hotkeyBarRecording = false;
        showErrorNotice(
            this, tr("无法开始录制"),
            tr("摄像头画中画无法启动：%1。\n本次录制未开始，请检查摄像头后重试。")
                .arg(detail.isEmpty() ? tr("摄像头没有输出画面") : detail));
        return;
    }

    // prepare 会打开采集源、协商编码器、写封装器文件头，耗时由设备和编码器决定，
    // 没有可靠上界。放到后台线程，UI 期间仍可重绘/响应关闭请求。
    m_prepareInFlight = true;
    m_prepareWatcher = new QFutureWatcher<QString>(this);
    connect(m_prepareWatcher, &QFutureWatcher<QString>::finished, this,
            &HydrocapMainWindow::onPrepareFinished);
    const config::HydrocapRecordingConfig config = makeConfig();
    // 输入钩子在这一步挂上：倒计时和正式开录都在准备完成之后，若等到开始录时才挂，
    // 准备/倒计时期间的快捷键和输入事件都会漏掉。快捷键只切换采集状态。
    if (m_recordInputActivity) {
        const bool hotkeySimple = m_hotkeyOverrideActive
            && m_hotkeyRecordMode != HotkeyRecordMode::CurrentConfig;
        const bool fullSources = !hotkeySimple && (m_advancedMode || m_inheritFullSources);
        QRectF placement = !fullSources ? QRectF(0, 0, 1, 1)
            : sourceHidden(SourceKind::Screen) ? QRectF() : m_screenPlacement;
        if (fullSources) {
            if (const auto* screen = screenInputLayer()) {
                QSize size(config.video.format.width, config.video.format.height);
                if (size.isEmpty()) {
                    size = mainTargetRect().size();
                }
                if (!size.isEmpty()) {
                    const auto bounds = sourceLayerRects(size, {sourceVisual(*screen)});
                    if (!bounds.empty() && !bounds.front().isEmpty()) {
                        placement = relativeRect(bounds.front(), QRect(QPoint(), size));
                    }
                }
            }
        }
        const auto shortcut = parseCaptureHotkey(m_inputActivityShortcut).value_or(CaptureHotkey{});
        if (!m_controller->startInputActivity(config.video, placement, shortcut.key, shortcut.modifiers)) {
            showErrorNotice(this, tr("输入轨未启动"),
                                 tr("无法启动输入记录。屏幕和音频录制会继续。"));
        }
    }
    m_prepareWatcher->setFuture(
        QtConcurrent::run([this, config] { return m_controller->prepare(config); }));
}

void HydrocapMainWindow::onPrepareFinished()
{
    if (m_prepareWatcher == nullptr) {
        return;
    }
    QFutureWatcher<QString>* watcher = m_prepareWatcher;
    m_prepareWatcher = nullptr;
    m_prepareInFlight = false;
    const QString error = watcher->result();
    watcher->deleteLater();

    if (m_quitRequested || m_quitAfterPrepare) {
        // 准备期间用户已经点了退出：这里补上真正关闭，closeEvent 会丢弃刚准备好的会话。
        m_quitAfterPrepare = false;
        QTimer::singleShot(0, this, &HydrocapMainWindow::quitApplication);
        return;
    }

    if (!error.isEmpty()) {
        m_controller->stopInputActivity();
        stopCameraOverlay();
        if (m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        clearHotkeyOverride();
        m_hotkeyBarRecording = false;
        applyState(port::HydrocapSessionState::Idle);
        showErrorNotice(this, tr("无法开始录制"), error);
        return;
    }
    continueAfterPrepare();
}

void HydrocapMainWindow::quitApplication()
{
    m_quitRequested = true;
    if (m_prepareInFlight) {
        // 此时关闭会被 closeEvent 拒绝（后台线程还在用控制器），记下请求等 prepare 结束。
        m_quitAfterPrepare = true;
        setHint(tr("正在准备编码器，结束后退出。"));
        return;
    }
    if (close()) {
        // 主窗口可能处于隐藏（录制时最小化到托盘）状态：此时 close() 不会触发
        // lastWindowClosed，必须显式结束事件循环，否则进程留在托盘里退不掉。
        QCoreApplication::quit();
    }
}

void HydrocapMainWindow::continueAfterPrepare()
{
    // 准备成功之后、倒计时开始之前就收起窗口：倒计时属于录制流程，用户勾了“开始录制时
    // 隐藏窗口”，却在倒计时这几秒里还看得见主窗口，既像设置没生效，也让倒计时期间的主
    // 窗口有机会被后面的采集/预览带进去。悬浮条和倒计时浮层都是独立顶层窗，不受影响；
    // 取消倒计时会走 restoreWindowAfterRecording() 把窗口放回来。
    // 归零必须同时写悬浮条：悬浮条在倒计时开始前就显示出来了，只改主窗口标签的
    // 话它会一直显示上一段的时长，直到倒计时结束才被 beginRecording() 覆盖。
    m_elapsedLabel->setText(QStringLiteral("00:00:00"));
    if (m_floatingBar != nullptr) {
        m_floatingBar->setElapsedText(QStringLiteral("00:00:00"));
    }
    enterRecordingWindowState();

    const int countdown = m_countdownCombo->currentData().toInt();
    if (countdown <= 0) {
        beginRecording();
        return;
    }

    // 倒计时由入口自己做：会话层的 countdown 字段不生效（见 hydrocaprecordingconfig.h）。
    // 按真实经过时间算剩余秒数，而不是每次 timeout 减一：定时器事件迟到时，
    // 减一法会让 3-2-1 忽快忽慢，甚至看起来"一下跳完"。
    m_countdownTotal = countdown;
    m_countdownLeft = countdown;
    if (m_countdownOverlay != nullptr) {
        // 叠在要录的那块区域中央；它自己用 WDA 排除了捕获，不会录进成片。
        m_countdownOverlay->start(countdownTargetRect(), countdown);
    }
    // 只有窗口会被用户拖动/缩放；全屏和区域模式目标固定，钩子函数自己会判断模式。
    startCountdownWindowWatch();

    // 计时从浮层真正显示出来之后才开始：首次 show/raise + WDA 设置本身可能占用
    // 几百毫秒，先启动时钟会把第一个数字（比如 3）吃掉，用户看到的就是 3 一闪而过。
    m_countdownClock.start();
    m_countdownTimer.start();

    // 必须在 timer 启动之后再 applyState：applyState() 靠 isActive() 判断“倒计时中”，
    // 进而把主按钮切成“停止”并锁住参数；先 apply 会让用户点第二下变成重新开始。
    applyState(port::HydrocapSessionState::Idle);
    m_stateText->setText(tr("%1 秒后开始…").arg(m_countdownLeft));
    m_stateDot->setStyleSheet(QStringLiteral("background:#fb8c00;border-radius:7px;"));
}

void HydrocapMainWindow::startRecording()
{
    const bool hotkeyOverride = m_hotkeyOverrideActive;
    const HotkeyRecordMode overrideMode = m_hotkeyRecordMode;
    if (m_screenshotInFlight) {
        setHint(tr("正在保存截图，请稍候再开始录制。"));
        return;
    }
    stopPreviewCapture();
    // 托盘那条"开始录制"与按钮连的是同一个槽，但按钮有 applyState() 在忙时禁用，
    // 托盘 action 没有这层保护。没有这个守卫，录制中从托盘点一次就会撞上控制器的
    // "上一次录制还在保存，请稍候"，beginRecording() 据此把界面复位成"就绪"——
    // 按钮全亮、参数可改，而录制、计时、悬浮条都还在跑。
    // 倒计时这一段要单独挡：这段时间控制器还没 start()，isBusy() 与 m_teardownPending
    // 都是 false，只看它们挡不住。不挡的话，从托盘再点一次会重新拉起计数器——
    // 10 秒数到 2 秒时误点，就会退回 10 秒。
    if (m_prepareInFlight) {
        setHint(tr("正在准备编码器，请稍候…"));
        return;
    }
    if (m_countdownTimer.isActive()) {
        setHint(tr("正在倒计时，点击「停止」可取消"));
        return;
    }
    if (m_controller->isBusy() || m_teardownPending) {
        setHint(tr("正在录制，请先停止当前录制"));
        return;
    }

    if (hotkeyOverride) {
        if (!hotkeyTargetReady(overrideMode)) {
            clearHotkeyOverride();
            setHint(tr("请先框选录制区域或选择仍处于打开状态的窗口"));
            return;
        }
    } else if (screenInputLayer() == nullptr) {
        // 模式选了区域/窗口但还没选：不弹选择器（那是"选择"按钮的事），也不偷偷按整屏录。
        if (m_captureMode == CaptureMode::Region && m_region.isEmpty()) {
            setHint(tr("请先点击「选择」框选录制区域"));
            return;
        }
        if (m_captureMode == CaptureMode::Window) {
            const HWND window = m_windowId.isEmpty()
                ? nullptr
                : reinterpret_cast<HWND>(static_cast<std::uintptr_t>(m_windowId.toULongLong()));
            if (window == nullptr || IsWindow(window) == FALSE) {
                setHint(tr("请先点击「选择」选取仍处于打开状态的窗口"));
                return;
            }
        }
    }

    QString directory = outputDirectory();
    if (directory.isEmpty()) {
        if (hotkeyOverride) clearHotkeyOverride();
        showErrorNotice(this, tr("无法开始录制"), tr("请先选择保存目录"));
        return;
    }
    if (!QDir().mkpath(directory)) {
        if (hotkeyOverride) clearHotkeyOverride();
        showErrorNotice(this, tr("无法开始录制"),
                             tr("目录不存在且创建失败：%1").arg(QDir::toNativeSeparators(directory)));
        return;
    }

    // 每次录制从一张白纸开始：上一次的箭头留到这一次会莫名其妙地烧进画面。
    // 覆盖层在 prepare 之前就建好并挂进处理器链，录制中再点“标”才能立刻生效。
    if (m_annotation == nullptr) {
        m_annotation = std::make_shared<HydrocapAnnotationOverlay>();
        m_annotation->installEventFilter(this);
        m_annotation->setTool(m_annotationTool);
        m_annotation->setColor(m_annotationColor);
        m_annotation->setWidthPixels(m_annotationWidth);
        connect(m_annotation.get(), &HydrocapAnnotationOverlay::closeRequested, this, [this] {
            if (m_floatingBar != nullptr) {
                m_floatingBar->setAnnotationActive(false);
            }
            toggleAnnotation(false);
        });
        connect(m_annotation.get(), &HydrocapAnnotationOverlay::strokesChanged, this,
                [this] { syncAnnotationToolbar(); });
    }
    if (m_annotationActive) {
        toggleAnnotation(false);
    }
    m_annotation->reset();
    m_processorChain.reset();
    if (m_frameTap != nullptr) {
        m_frameTap->clear();
    }

    m_elapsedLabel->setText(QStringLiteral("00:00:00"));
    m_lastMetricsText = tr("帧 0 · 丢帧 0 · 0.0 MB · 0.0 fps");
    setMetricsText(m_lastMetricsText);
    setHint(QString());

    // 点击开始这一刻的取值就是"用户认下的参数"，先落盘：即使随后录制崩了、进程被强杀，
    // 下次启动也还是这一套，不必重填。
    // 必须放在清提示之后：保存失败的那句话写在前面，会被上面这一行 `setHint(QString())` 抹掉。
    if (!persistSettings()) {
        showSaveFailure(tr("参数未能保存"));
    }
    if (m_floatingBar != nullptr) {
        m_floatingBar->setPaused(false);
    }

    // 钩子挂在这里而不是 beginRecording() 里：倒计时可能长达 10 秒，用户在这段时间里
    // 往往就开始操作了。挂到倒计时结束，那 10 秒的点击一个都记不到——而"开抓前挂好"
    // 这件事本身也只能在这里做到，因为 start() 一返回采集线程就已经在出帧了。
    //
    // 挂不上就**不开始**：配置里 clickHighlight 是开着的，照常录下去而画面里一个光圈
    // 都没有，比明确报错更糟。先 detach（attach 失败可能已经挂了一半），再复位。
    if (recordingClickEnabled()) {
        if (m_clickHook == nullptr) {
            m_clickHook = std::make_unique<capture::HydrocapMouseHook>();
        }
        // attach() 幂等：上一次因为 start() 失败而被摘掉之后，这里照常重挂；
        // 万一它还挂着（同一张表），也直接返回成功。
        const HydrocapStatus hooked = m_clickHook->attach(m_clickHotspot);
        if (failed(hooked)) {
            m_clickHook->detach();
            const auto message = tr("无法启动点击光圈。请关闭「将点击光圈录入视频」后重试。");
            setHint(message);
            if (hotkeyOverride) clearHotkeyOverride();
            showErrorNotice(this, tr("无法开始录制"), message);
            return;
        }
    } else if (m_clickHook != nullptr) {
        // 这一轮没勾高亮：上一次可能还挂着（例如倒计时取消那条路走过的补挂）。
        // 不摘的话它还会往热点表里写，而这次没有采集源在读它。
        m_clickHook->detach();
    }

    // 无论有没有倒计时，顺序都必须一样：启动设备 → prepare 成功 → 收起窗口 → 开始倒计时/录制。
    // 立即开始模式以前直接进 beginRecording()，窗口在 start() 内部 prepare 之前就被收掉了，
    // 用户会看到窗口先消失、然后干等编码器；这里先把准备做完再收窗口。
    // prepare 在后台线程，返回后由 onPrepareFinished() 接上倒计时或立即开始。
    m_hotkeyBarRecording = m_quickBarStartPending;
    startPreparing();
}

void HydrocapMainWindow::startCountdownWindowWatch()
{
    const quintptr desired = activeTargetWindowHandle();
    if (desired == 0) {
        stopCountdownWindowWatch();
        return;
    }
    const HWND window = reinterpret_cast<HWND>(desired);
    if (window == nullptr || IsWindow(window) == FALSE) {
        stopCountdownWindowWatch();
        return;
    }
    if (m_countdownWindowHook != 0 && m_countdownWatchedWindow == desired) {
        return;
    }
    stopCountdownWindowWatch();

    DWORD processId = 0;
    (void)GetWindowThreadProcessId(window, &processId);
    if (processId == 0) {
        return;
    }

    // 进程外钩子：只要目标进程里有窗口位置变化就回调，不需要我们自己轮询。
    // 线程 id 传 0 = 该进程所有线程；EVENT_OBJECT_LOCATIONCHANGE 覆盖拖动和缩放。
    const HWINEVENTHOOK hook = SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
        onCountdownWindowEvent, processId, 0, WINEVENT_OUTOFCONTEXT);
    if (hook == nullptr) {
        // 挂不上就保持当前位置，不退回轮询：用户明确要求事件驱动。
        return;
    }

    m_countdownWindowHook = reinterpret_cast<quintptr>(hook);
    m_countdownWatchedWindow = reinterpret_cast<quintptr>(window);
    auto state = QSharedPointer<CountdownWindowHookState>::create();
    state->owner = this;
    state->window = reinterpret_cast<quintptr>(window);
    QMutexLocker locker(&g_countdownHookMutex);
    g_countdownHookOwners.insert(hook, state);
}

void HydrocapMainWindow::stopCountdownWindowWatch()
{
    m_targetFollowTimer.stop();
    m_countdownWatchedWindow = 0;
    if (m_countdownWindowHook == 0) {
        return;
    }

    const HWINEVENTHOOK hook = reinterpret_cast<HWINEVENTHOOK>(m_countdownWindowHook);
    m_countdownWindowHook = 0;
    {
        // 先断映射再摘钩子：这样即使系统已经派发了一个排队回调，也只会查到空。
        QMutexLocker locker(&g_countdownHookMutex);
        g_countdownHookOwners.remove(hook);
    }
    (void)UnhookWinEvent(hook);
}

void HydrocapMainWindow::onCountdownWindowMoved(qulonglong window)
{
    if (m_countdownWatchedWindow == 0
        || static_cast<quintptr>(window) != m_countdownWatchedWindow
        || m_countdownWatchedWindow != activeTargetWindowHandle()) {
        return;
    }
    scheduleTargetFollow();
}

void HydrocapMainWindow::tickCountdown()
{
    const qint64 elapsedMs = m_countdownClock.isValid() ? m_countdownClock.elapsed() : 0;
    // 向下取整：经过 0–999ms 仍显示 3，1000ms 才显示 2，3000ms 显示 0。
    // 若向上取整，第一个 100ms 刷新就会把 3 直接减成 2，用户几乎看不到 3。
    const int remaining =
        std::max(0, m_countdownTotal - static_cast<int>(elapsedMs / 1000));
    if (remaining > 0) {
        if (remaining == m_countdownLeft) {
            return;
        }
        m_countdownLeft = remaining;
        m_stateText->setText(tr("%1 秒后开始…").arg(m_countdownLeft));
        if (m_countdownOverlay != nullptr) {
            m_countdownOverlay->setSeconds(m_countdownLeft);
        }
        return;
    }

    m_countdownLeft = 0;
    m_countdownClock.invalidate();
    m_countdownTimer.stop();
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    beginRecording();
}

void HydrocapMainWindow::beginRecording()
{
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    // 倒计时结束时先把计时器归零，再显示工具栏：上一次停止后标签里还留着上一段的
    // 时长，而工具栏一出现就会把那个值同步过去，用户会以为这次从上一段接着录。
    m_elapsedLabel->setText(QStringLiteral("00:00:00"));
    // 先把"正在准备…"画出来。下面这一次调用在同一个线程里同步开设备、协商编码器、
    // 建封装器；内核发的 Preparing 是排队事件，要等它返回才会被处理，不在这里先切一次，
    // 用户点完按钮看到的就是一动不动的"就绪"，然后直接跳到"正在录制"。
    // ExcludeUserInputEvents：这期间不接受第二次点击，避免重入。
    applyState(port::HydrocapSessionState::Preparing);
    // 编码方式是"硬件"时，或者"自动"下选了 60fps（自动会走硬件），准备阶段会花几秒
    // 初始化硬件编码器；这段时间界面仍是同步等待，把原因写进提示行，别让人以为程序死了。
    // 提示行里已经有内容时（例如"参数未能保存"）不覆盖它——那条信息更重要。
    const auto encoderPreference =
        m_encoderCombo != nullptr
            ? static_cast<port::HydrocapEncoderPreference>(m_encoderCombo->currentData().toInt())
            : port::HydrocapEncoderPreference::Auto;
    const int selectedFps = m_fpsCombo != nullptr ? m_fpsCombo->currentData().toInt() : 0;
    const bool hardwareLikely = encoderPreference == port::HydrocapEncoderPreference::Hardware
        || (encoderPreference == port::HydrocapEncoderPreference::Auto && selectedFps > 30);
    bool hardwareHintShown = false;
    if (hardwareLikely && m_hintLabel->text().isEmpty()) {
        setHint(tr("正在启动硬件编码器（首次可能需要数秒）…"));
        hardwareHintShown = true;
    }
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

    // 钩子已经在 startRecording() 里挂好了（倒计时之前，见那里的说明）。这里只负责
    // 在 start() 失败时把它摘掉：这次没开始，留着它只会一路往热点表里写。
    const bool wantHighlight = recordingClickEnabled();

    // 在 start() **之前**就把窗口收掉/最小化：start() 一返回采集线程就已经在出帧了，
    // 等 Recording 状态事件再收，前几帧会把主窗口录进去。失败时下面会恢复。
    // 有倒计时的那条路已经在倒计时开始前收过了，这里不能重复收：重复摆悬浮条会覆盖
    // 用户在倒计时里拖动的位置。
    if (!m_recordingWindowStateEntered) {
        enterRecordingWindowState();
    }
    if (m_floatingBar != nullptr) {
        m_floatingBar->setElapsedText(QStringLiteral("00:00:00"));
    }

    const auto config = makeConfig();
    const QString error = m_controller->start(config);
    if (!error.isEmpty()) {
        m_controller->stopInputActivity();
        // 控制器已经把这次 start 的排队回调作废，状态只能由这里复位。
        stopCameraOverlay();
        if (wantHighlight && m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        if (m_floatingBar != nullptr) {
            m_floatingBar->hide();
        }
        restoreWindowAfterRecording();
        m_hotkeyBarRecording = false;
        applyState(port::HydrocapSessionState::Idle);
        showErrorNotice(this, tr("无法开始录制"), error);
        clearHotkeyOverride();
        return;
    }
    // 只收掉自己加的那条（以及高亮模式下可能残留的钩子提示）；"参数未能保存"这类
    // 提示要留到用户看见为止。
    if (hardwareHintShown || wantHighlight) {
        setHint(QString());
    }

    // 摄像头已经在 prepare 阶段启动；这里不再重复 start，避免重新打开设备把
    // 已经稳定的画中画清掉。
}

void HydrocapMainWindow::stopRecording()
{
    // prepare 在后台线程里开着设备/编码器，此时没有可取消的会话；让用户等到完成或
    // 失败，避免在控制器仍被后台线程访问时去 discard/stop。
    if (m_prepareInFlight) {
        setHint(tr("正在准备编码器，请稍候…"));
        return;
    }
    // 倒计时阶段按"停止"= 取消这一次开始。
    // 钩子已经在 beginRecording() 之前挂上了（为了不丢开抓前的点击），这里必须摘掉：
    // 视频根本没开始，留着它只会一路往热点表里写，下次开录时表里躺着这轮的点击。
    if (m_countdownTimer.isActive()) {
        m_countdownTimer.stop();
        m_countdownClock.invalidate();
        stopCountdownWindowWatch();
        // 倒计时开始前已经打开了设备/编码器，取消时一并释放，否则会一直占着
        // 摄像头/麦克风和硬件编码器，下一次开始也会被自己挡住。
        m_controller->discardPrepared();
        stopCameraOverlay();
        toggleAnnotation(false);
        if (m_countdownOverlay != nullptr) {
            m_countdownOverlay->finish();
        }
        // 倒计时开始前已经把主窗口收起来了（见 startRecording），取消时必须把它放回来：
        // 否则用户按了“取消”，窗口还藏在托盘里，只剩一条悬浮条。
        if (m_floatingBar != nullptr) {
            m_floatingBar->hide();
        }
        restoreWindowAfterRecording();
        m_hotkeyBarRecording = false;
        if (m_clickHook != nullptr) {
            m_clickHook->detach();
        }
        applyState(port::HydrocapSessionState::Idle);
        setHint(tr("已取消"));
        clearHotkeyOverride();
        return;
    }

    // 从这一刻起，到 finished / failed 到达为止，都不能开始下一次录制：控制器要等后台
    // 保存线程 join 完、录制锁放掉才接得住 start()。保存很快时 Completed 那条状态事件
    // 会先到，它只说明内核写完了文件，不代表控制器已经空闲——见 applyState() 里的说明。
    m_teardownPending = true;

    // 停止之后不会再有帧进入合成器，设备可以立刻放掉；编码器/封装器的收尾仍由控制器负责。
    stopCameraOverlay();
    toggleAnnotation(false);

    // 立刻摘钩子，不等 finished：从这一刻到文件写完（含换封装）可能有好几百毫秒，
    // 这期间的点击还会往热点表里写。表容量是 8，塞满了会把下一轮开头的点击挤掉。
    // `detach()` 幂等，onFinished / onFailed 里再调一次没有副作用。
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    // 停止一按就收起悬浮条、把主窗口摆回用户面前，再去等保存：保存可能要几百毫秒到
    // 几秒，让用户对着一个点不动的悬浮条干等，不如直接看到主窗口里的进度提示。
    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    bringWindowBackForSaving();

    // 保存跑在后台线程里，界面先显示"正在保存"；按钮由状态回调重新启用。
    m_startButton->setEnabled(false);
    m_pauseButton->setEnabled(false);
    setMetricsText(tr("正在保存录制，请稍候…"));
    m_controller->stop();
}

void HydrocapMainWindow::togglePause()
{
    const QString error = m_paused ? m_controller->resume() : m_controller->pause();
    if (!error.isEmpty()) {
        showErrorNotice(this, tr("无法切换暂停"), error);
    }
}

void HydrocapMainWindow::browseForDirectory()
{
    const QString directory = QFileDialog::getExistingDirectory(
        this, tr("选择保存目录"), outputDirectory(), QFileDialog::ShowDirsOnly);
    if (!directory.isEmpty()) {
        m_directoryEdit->setText(QDir::toNativeSeparators(directory));
    }
}

void HydrocapMainWindow::openOutputFolder()
{
    // 有成品时直接让资源管理器把那个文件选中：按"打开文件夹"的人十有八九是在找刚录的那一个，
    // 打开目录之后还要在一堆 hydrocap_YYYYMMDD_HHMMSS.mp4 里靠时间戳挨个认。
    // 文件被移走/删掉时（onFinished 之后用户可能已经整理过）就退回开目录，不报错——
    // 这时"目录在哪"仍然是有用的答案。
    if (!m_lastOutput.isEmpty()) {
        const QFileInfo info(m_lastOutput);
        if (info.exists()) {
            const QString native = QDir::toNativeSeparators(info.absoluteFilePath());
            // 路径里带空格时必须整体作为一个参数传：分开传的话 explorer 会在第一个空格处
            // 截断，然后打开一个不存在的路径。
            if (QProcess::startDetached(QStringLiteral("explorer.exe"),
                                        {QStringLiteral("/select,") + native})) {
                return;
            }
        }
    }

    const QString directory = outputDirectory();
    if (directory.isEmpty()) {
        showErrorNotice(this, tr("无法打开保存目录"), tr("尚未设置保存目录"));
        return;
    }
    // 还没录过时目录可能不存在：先建出来，否则资源管理器会打开失败，用户以为按钮坏了。
    if (!QDir().mkpath(directory)) {
        showErrorNotice(this, tr("无法打开保存目录"),
                        tr("无法创建保存目录：%1").arg(QDir::toNativeSeparators(directory)));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(directory));
}

void HydrocapMainWindow::openRecordingFromDisk()
{
    qInfo().noquote() << "[main] 打开录制文件对话框";
    const QString file = QFileDialog::getOpenFileName(
        this, tr("打开录制"), outputDirectory(), tr("视频 (*.mp4 *.mkv);;所有文件 (*)"));
    if (file.isEmpty()) {
        return;
    }
    openRecording(file);
}

void HydrocapMainWindow::openRecording(const QString& file)
{
    qInfo().noquote() << "[main] 打开录制 file=" << file;
    if (m_playerPage == nullptr) {
        // 不给主窗口当父窗口：被拥有（owned）的顶层窗口会折叠到左下角，无法正常最小化。
        m_playerPage = new HydrocapPlayerPage(nullptr);
    }
    m_playerPage->setRecordingsDirectory(outputDirectory());
    m_playerPage->setPostProcessFactory(m_runtime.postProcess.get());
    m_playerPage->openFile(file);
}

void HydrocapMainWindow::ensureFloatingBar()
{
    if (m_floatingBar != nullptr) {
        return;
    }
    // 同样不给主窗口当父窗口：有 owner 的 tool window 会跟着主窗口一起最小化，
    // 用户点最小化后连"停止"都找不到。生命周期由析构函数手动管理。
    m_floatingBar = new HydrocapFloatingBar(nullptr);
    // 录制中主窗口可能已被收起（托盘/最小化），悬浮条是用户唯一能点到的入口，
    // 所以截图也挂在这里；takeScreenshot() 自己会写提示，不依赖主窗口可见。
    connect(m_floatingBar, &HydrocapFloatingBar::screenshotRequested, this,
            &HydrocapMainWindow::takeScreenshot);
    connect(m_floatingBar, &HydrocapFloatingBar::annotationToggled, this,
            &HydrocapMainWindow::toggleAnnotation);
    connect(m_floatingBar, &HydrocapFloatingBar::pauseToggled, this,
            &HydrocapMainWindow::togglePause);
    connect(m_floatingBar, &HydrocapFloatingBar::dragged, this, [this] {
        m_floatingBarUserPositioned = true;
    });

    connect(m_floatingBar, &HydrocapFloatingBar::stopRequested, this,
            &HydrocapMainWindow::stopRecording);
    connect(m_floatingBar, &HydrocapFloatingBar::restoreRequested, this,
            &HydrocapMainWindow::restoreWindow);
}

void HydrocapMainWindow::placeFloatingBarInTarget()
{
    if (m_floatingBar == nullptr) {
        return;
    }

    QRect target = countdownTargetRect();
    if (target.isEmpty()) {
        // 目标暂时读不到（窗口已关/屏幕切换中）时至少放到当前鼠标所在的屏幕。
        QScreen* screen = QGuiApplication::screenAt(QCursor::pos());
        if (screen == nullptr) {
            screen = QGuiApplication::primaryScreen();
        }
        if (screen != nullptr) {
            target = screen->availableGeometry();
        }
    }
    if (target.isEmpty()) {
        return;
    }

    if (!m_floatingBar->isVisible()) {
        // 显示之后再跟随拖动时尺寸不会变，不必每帧重排布局。
        m_floatingBar->adjustSize();
    }
    const QSize size = m_floatingBar->size();

    // 先按目标区域摆，再约束到屏幕工作区：任务栏、自动隐藏任务栏滑出的位置都要让开，
    // 否则悬浮条会被任务栏盖住，"停止"就点不到了。
    QScreen* screen = QGuiApplication::screenAt(target.center());
    if (screen == nullptr) {
        screen = QGuiApplication::primaryScreen();
    }
    const QRect available = screen != nullptr ? screen->availableGeometry() : QRect();
    const HydrocapTaskbarInfo taskbar = queryTaskbar(screen);
    const QRect placed = placeFloatingBar(target, size, available, taskbar);
    if (placed.isValid()) {
        if (m_floatingBar->pos() != placed.topLeft()) {
            m_floatingBar->move(placed.topLeft());
        }
        return;
    }

    int x = target.left() + (target.width() - size.width()) / 2;
    int y = target.top() + 12;
    const QPoint fallback(x, y);
    if (m_floatingBar->pos() != fallback) {
        m_floatingBar->move(fallback);
    }
}

void HydrocapMainWindow::restoreWindow()
{
    showNormal();
    raise();
    activateWindow();
}

void HydrocapMainWindow::onStateChanged(port::HydrocapSessionState state)
{
    if (state == port::HydrocapSessionState::Failed) {
        // 失败之后控制器还要在后台 teardown（join 采集线程、关编码器、abort 封装器），
        // 录制锁到那时才放。与点"停止"一样，这段时间不许开始下一次，关窗也别再问一遍。
        m_teardownPending = true;

        // 悬浮条与主窗口也按"停止"同一套处理：teardown 同样要几百毫秒到几秒，
        // 挂着一条点不动的悬浮条、窗口还不见，用户会以为程序死了。恢复统计行与
        // 失败提示仍等 onFailed()——那时后台已经收完尾。
        if (m_floatingBar != nullptr) {
            m_floatingBar->hide();
        }
        bringWindowBackForSaving();
    }

    m_paused = state == port::HydrocapSessionState::Paused;

    switch (state) {
    case port::HydrocapSessionState::Recording:
        // 窗口已经在 beginRecording() 里按设置收掉了（必须在 start() 之前，否则前几帧
        // 会把主窗口录进去）。这里只同步悬浮条外观。
        syncFloatingBar(state);
        break;
    case port::HydrocapSessionState::Paused:
        syncFloatingBar(state);
        break;
    default:
        break;
    }

    if (m_tray != nullptr) {
        const bool recording = state == port::HydrocapSessionState::Recording
                               || state == port::HydrocapSessionState::Paused;
        m_tray->setIcon(makeRecordingIcon(
            QColor(QString::fromUtf8(stateColor(state)))));
        m_tray->setToolTip(recording ? tr("hydrocap — 正在录制") : tr("hydrocap"));
    }

    applyState(state);
}

void HydrocapMainWindow::syncFloatingBar(port::HydrocapSessionState state)
{
    if (m_floatingBar == nullptr) {
        return;
    }
    m_floatingBar->setElapsedText(m_elapsedLabel->text());
    m_floatingBar->setPaused(state == port::HydrocapSessionState::Paused);
}

void HydrocapMainWindow::setAdvancedMode(bool advanced)
{
    const bool modeChanged = advanced != m_advancedMode;
    m_advancedMode = advanced;
    if (m_modeButton != nullptr) {
        m_modeButton->setToolButtonStyle(Qt::ToolButtonIconOnly);
        m_modeButton->setText(QString());
        m_modeButton->setIcon(icon(advanced ? HydrocapIcon::Minimize : HydrocapIcon::Expand));
        m_modeButton->setToolTip(advanced ? tr("切换到简洁模式") : tr("切换到完整模式"));
        m_modeButton->setAccessibleName(m_modeButton->toolTip());
    }
    if (m_paramsForm == nullptr) {
        return;
    }

    for (QWidget* setting : {static_cast<QWidget*>(m_fpsCombo),
                             static_cast<QWidget*>(m_qualityCombo),
                             static_cast<QWidget*>(m_bitrateSpin),
                             static_cast<QWidget*>(m_audioDeviceCombo),
                             static_cast<QWidget*>(m_audioDevice2Combo),
                             static_cast<QWidget*>(m_backendCombo),
                             static_cast<QWidget*>(m_encoderCombo),
                             static_cast<QWidget*>(m_templateEdit)}) {
        m_paramsForm->setRowVisible(setting, false);
    }
    m_paramsForm->setRowVisible(m_volumeRow, false);
    m_paramsForm->setRowVisible(m_clickRow, false);
    m_paramsForm->setRowVisible(m_directoryRow, false);
    m_paramsForm->setRowVisible(m_audioModeCombo, false);
    m_paramsForm->setRowVisible(m_resolutionRow, !advanced);
    m_paramsForm->setRowVisible(m_containerCombo, !advanced);
    m_paramsForm->setRowVisible(m_countdownCombo, !advanced);
    m_paramsForm->setRowVisible(m_resolutionLabel, advanced);
    m_paramsForm->setRowVisible(m_sourceRow, advanced || !m_inheritFullSources);
    m_paramsForm->setRowVisible(m_backendCombo, advanced);
    m_refreshTargetsButton->setVisible(advanced);
    m_previewBox->setVisible(advanced);
    // 简洁模式保持紧凑，编辑/历史入口仍在工具栏和托盘里。
    menuBar()->setVisible(advanced);

    if (modeChanged && advanced) {
        m_paramsScroll->hide();
        m_sourcesDock->setVisible(m_sourcesVisible);
        resizeDocks({m_sourcesDock}, {330}, Qt::Horizontal);
        resize(qMax(width(), 1080), qMax(height(), 640));
    } else if (modeChanged) {
        setPreviewDrawingEditing(false);
        stopPreviewCamera();
        m_sourcesVisible = !m_sourcesDock->isHidden();
        m_sourcesDock->hide();
        m_workspaceLayout->insertWidget(1, m_paramsScroll, 1);
        m_paramsScroll->show();
        resize(480, 360);
    }

    if (advanced) {
        refreshSourceList();
        if (modeChanged) {
            schedulePreviewRefresh();
        }
    } else {
        m_previewRefreshTimer->stop();
        stopPreviewCapture();
        ++m_previewRevision;
    }
}

void HydrocapMainWindow::enterRecordingWindowState()
{
    // 悬浮条先出来：它起不来时不能把窗口藏掉，否则用户既看不到画面也点不到"停止"。
    // 显示之前先按录制区域摆好，避免它落在上次拖动的位置。
    if (m_floatingBar != nullptr) {
        m_floatingBarUserPositioned = false;
        placeFloatingBarInTarget();
        m_floatingBar->show();
        // 实验开关：把悬浮条放到更高的 window band，压过任务栏。接口失败时保持普通置顶，
        // 位置仍由上面的工作区避让保证可见。
        applyWindowBand(m_floatingBar, m_floatingBarHighBand);
    }
    // 即使下面因为窗口本就不可见而提前返回，也记成"已进入"：调用方（beginRecording）
    // 据此不再重复摆悬浮条。
    m_recordingWindowStateEntered = true;
    if (!isVisible()) {
        // 测试/无窗口场景：只维护悬浮条，不动窗口显隐。
        return;
    }

    switch (m_minimizeMode) {
    case HydrocapMinimizeMode::None: {
        // 留在屏幕上，但排除出捕获：否则录制画面里会有一个自己的窗口。
        const HWND handle = reinterpret_cast<HWND>(winId());
        m_excludedFromCapture = handle != nullptr
            && SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE) != FALSE;
        break;
    }
    case HydrocapMinimizeMode::Taskbar:
        showMinimized();
        break;
    case HydrocapMinimizeMode::Tray:
        m_hiddenByRecording = true;
        hide();
        break;
    }
}

void HydrocapMainWindow::restoreWindowAfterRecording()
{
    if (m_excludedFromCapture) {
        const HWND handle = reinterpret_cast<HWND>(winId());
        if (handle != nullptr) {
            (void)SetWindowDisplayAffinity(handle, WDA_NONE);
        }
        m_excludedFromCapture = false;
    }

    const bool wasHidden = m_hiddenByRecording;
    m_hiddenByRecording = false;
    m_recordingWindowStateEntered = false;
    if (m_hotkeyBarRecording) {
        // 快捷键工具栏发起的录制结束后不主动把主窗口弹出来（隐藏状态下弹回来会显示成
        // 空白卡死的窗口）；成功时由 onFinished() 打开录制列表。
        return;
    }
    if (wasHidden || isMinimized()) {
        restoreWindow();
    }
}

void HydrocapMainWindow::bringWindowBackForSaving()
{
    if (m_hotkeyBarRecording) {
        // 快捷键工具栏发起的录制：保存期间也不要叫回主窗口，结束后统一打开录制列表。
        m_hiddenByRecording = false;
        return;
    }
    // 窗口在录制开始时可能被藏起来或最小化了（见 enterRecordingWindowState）。
    // 先补一次"排除出捕获"：采集线程此刻还在退出的路上，刚显示出来的窗口会被抓进最后几帧。
    // Tray/Taskbar 模式录制时窗口本来是藏着的，靠"看不见"躲开采集；一旦提前显示就得靠 WDA。
    // 清理留给 restoreWindowAfterRecording()——那时采集线程已经 join，窗口再被录到也无所谓。
    if (!m_excludedFromCapture) {
        const HWND handle = reinterpret_cast<HWND>(winId());
        m_excludedFromCapture = handle != nullptr
            && SetWindowDisplayAffinity(handle, WDA_EXCLUDEFROMCAPTURE) != FALSE;
    }

    const bool wasHidden = m_hiddenByRecording;
    m_hiddenByRecording = false;
    if (wasHidden || isMinimized()) {
        restoreWindow();
    } else if (isVisible()) {
        // 一直留在屏幕上（最小化方式为"不处理"）时也提到前台：否则"正在保存"可能被
        // 别的窗口盖着，用户只看到悬浮条消失，以为程序卡住了。
        raise();
        activateWindow();
    }
}

QRect HydrocapMainWindow::mainTargetRect() const
{
    const QVector<HydrocapScreenMap> maps = screenMaps();
    auto mode = m_captureMode;
    auto windowId = m_windowId;
    auto region = m_region;
    auto monitor = m_targetCombo->currentData().toString();
    if (const auto* layer = screenInputLayer()) {
        config::HydrocapVideoTrackConfig target;
        applyScreenTarget(target, sourceLayerConfig(*layer));
        mode = target.regionEnabled ? CaptureMode::Region
             : !target.windowId.empty() ? CaptureMode::Window : CaptureMode::Monitor;
        windowId = QString::fromStdString(target.windowId);
        region = QRect(target.regionX, target.regionY, target.regionWidth, target.regionHeight);
        monitor = QString::fromStdString(target.deviceId);
    }
    if (mode == CaptureMode::Window) {
        if (windowId.isEmpty()) {
            return {};
        }
        const HWND window = reinterpret_cast<HWND>(
            static_cast<std::uintptr_t>(windowId.toULongLong()));
        RECT client{};
        POINT origin{};
        if (window != nullptr && GetClientRect(window, &client) != FALSE
            && ClientToScreen(window, &origin) != FALSE) {
            // 窗口录制抓的是客户区；倒计时叠层与悬浮条也必须对准客户区，否则会偏到
            // 标题栏/边框上，看起来像"没跟着窗口走"。
            const QRect physical(origin.x, origin.y, client.right - client.left,
                                 client.bottom - client.top);
            const QRect logical = physicalToLogical(physical, maps);
            if (!logical.isEmpty()) {
                return logical;
            }
        }
        // 客户区读不到（窗口正在销毁等）再退回整窗，至少还有个大致位置。
        RECT rect{};
        if (window != nullptr && GetWindowRect(window, &rect) != FALSE) {
            const QRect logical = physicalToLogical(
                QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top), maps);
            if (!logical.isEmpty()) {
                return logical;
            }
        }
    } else if (mode == CaptureMode::Region) {
        if (region.isEmpty()) {
            return {};
        }
        const QRect logical = physicalToLogical(region, maps);
        if (!logical.isEmpty()) {
            return logical;
        }
    } else {
        const QString prefix = QStringLiteral("monitor:");
        if (monitor.startsWith(prefix)) {
            bool ok = false;
            const int index = monitor.mid(prefix.size()).toInt(&ok);
            const QList<QScreen*> screens = QGuiApplication::screens();
            if (ok && index >= 0 && index < screens.size()) {
                return screens[index]->geometry();
            }
        }
        if (QScreen* screen = QGuiApplication::screenAt(QCursor::pos())) {
            return screen->geometry();
        }
    }
    return {};
}

QRect HydrocapMainWindow::countdownTargetRect() const
{
    if (m_hotkeyOverrideActive) {
        return hotkeyTargetRect(m_hotkeyRecordMode);
    }
    return mainTargetRect();
}

void HydrocapMainWindow::openSettings()
{
    openSettingsPage(std::nullopt);
}

void HydrocapMainWindow::openSettingsPage(std::optional<SourceKind> source)
{
    const auto current = collectSettings();
    const bool inherited = !m_advancedMode && m_inheritFullSources;
    const auto initial = !source && inherited
        ? withSharedRecordingSettings(m_inactiveSources, current) : current;
    HydrocapSettingsDialog dialog(m_runtime, initial, this);
    using Module = HydrocapSettingsDialog::Module;
    if (source.has_value()) {
        switch (*source) {
        case SourceKind::Microphone: dialog.showModule(Module::Microphone); break;
        case SourceKind::SystemAudio: dialog.showModule(Module::SystemAudio); break;
        case SourceKind::Camera: dialog.showModule(Module::Camera); break;
        case SourceKind::Cursor: dialog.showModule(Module::Cursor); break;
        case SourceKind::Click: dialog.showModule(Module::Click); break;
        default: break;
        }
    } else {
        dialog.showGlobalSettings();
    }
    HydrocapRecordingSettings edited;
    for (;;) {
        if (dialog.exec() != QDialog::Accepted) {
            return;
        }
        edited = dialog.settings();
        if (registerCaptureShortcuts(edited.screenshotShortcut, edited.recordingShortcut,
                                     edited.inputActivityShortcut)) {
            break;
        }
        showBlockingErrorNotice(
            this, tr("快捷键不可用"),
            tr("请重新选择快捷键，其他设置不会丢失。\n每组需包含修饰键和一个字母、数字或功能键，"
               "各组快捷键不能重复。截图和录屏快捷键也不能被系统或其他程序占用。"));
    }
    if (!source && !m_advancedMode && inherited != edited.inheritFullSources) {
        if (edited.inheritFullSources) {
            auto full = withSharedRecordingSettings(m_inactiveSources, edited);
            m_inactiveSources = edited;
            edited = std::move(full);
        } else {
            m_inactiveSources = current;
        }
        applySourceProfile(edited);
    } else {
        if (!source && (m_advancedMode || inherited)) {
            edited = withSharedRecordingSettings(current, edited);
        }
        applySettings(edited);
    }
    updateResolutionHint();
    if (!persistSettings()) {
        showSaveFailure(tr("设置未能保存"));
    } else {
        setHint(tr("设置已保存"));
    }
}

void HydrocapMainWindow::showRecordingList()
{
    if (m_playerPage == nullptr) {
        m_playerPage = new HydrocapPlayerPage(nullptr);
    }
    // 列表就在播放器左侧：打开它不会开始播放，点列表项也不会把列表关掉。
    m_playerPage->setRecordingsDirectory(outputDirectory());
    // 这一页同时是剪辑页：从「录制历史」进去也得能剪，否则同一条链路会有两种能力。
    m_playerPage->setPostProcessFactory(m_runtime.postProcess.get());
    m_playerPage->showRecordingList();
}

void HydrocapMainWindow::openEditor()
{
    qInfo().noquote() << "[main] 进入剪辑页面 directory=" << outputDirectory();
    if (m_playerPage == nullptr) {
        m_playerPage = new HydrocapPlayerPage(nullptr);
    }
    m_playerPage->setRecordingsDirectory(outputDirectory());
    m_playerPage->setPostProcessFactory(m_runtime.postProcess.get());
    m_playerPage->showEditPanel();
}

void HydrocapMainWindow::onElapsed(qint64 milliseconds)
{
    const QString text = formatElapsed(milliseconds);
    m_elapsedLabel->setText(text);
    if (m_floatingBar != nullptr) {
        m_floatingBar->setElapsedText(text);
    }
}

void HydrocapMainWindow::onMetrics(quint64 frames, quint64 droppedFrames, double fps, quint64 bytes)
{
    m_lastMetricsText = tr("帧 %1 · 丢帧 %2 · %3 · %4 fps")
                            .arg(frames)
                            .arg(droppedFrames)
                            .arg(formatBytes(bytes))
                            .arg(fps, 0, 'f', 1);
    setMetricsText(m_lastMetricsText);
}

void HydrocapMainWindow::onFinished(const QString& outputPath)
{
    // 走到这里说明控制器已经 join 了保存线程、放掉了录制锁，下一次录制真的能开始了。
    m_teardownPending = false;
    m_paused = false;
    if (m_processorChain != nullptr) {
        m_processorChain->reportProfile();
    }
    if (m_frameTap != nullptr) {
        m_frameTap->clear();
    }
    stopCameraOverlay();
    toggleAnnotation(false);
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    // 钩子跟录制同生共死：不收的话，停止之后每次点击还会往热点表里写，
    // 下一次开录前那几帧就会带上"上次的点击"。detach 幂等，重复调没有副作用。
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    const bool hotkeyRecording = m_hotkeyBarRecording;
    restoreWindowAfterRecording();
    m_hotkeyBarRecording = false;

    m_lastOutput = outputPath;

    // 保存期间那一行写的是"正在保存录制，请稍候…"，现在结束了得把它换回最后一组统计，
    // 否则用户会看到一句永远停在"请稍候"的提示。
    if (!m_lastMetricsText.isEmpty()) {
        setMetricsText(m_lastMetricsText);
    }
    applyState(port::HydrocapSessionState::Completed);
    clearHotkeyOverride();
    if (hotkeyRecording) {
        // 快捷键工具栏发起的录制结束后打开录制列表，而不是把可能隐藏着的主窗口弹出来。
        showRecordingList();
    }

}

void HydrocapMainWindow::onFailed(const QString& message)
{
    // 失败之后控制器也已保存完毕（可能没有保存线程），按钮同样要放开。
    m_teardownPending = false;
    m_paused = false;
    if (m_processorChain != nullptr) {
        m_processorChain->reportProfile();
    }
    if (m_frameTap != nullptr) {
        m_frameTap->clear();
    }
    stopCameraOverlay();
    toggleAnnotation(false);
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    if (m_clickHook != nullptr) {
        m_clickHook->detach();
    }

    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    restoreWindowAfterRecording();
    m_hotkeyBarRecording = false;
    setMetricsText(tr("已停止（失败）"));
    applyState(port::HydrocapSessionState::Failed);
    showErrorNotice(this, tr("录制失败"), message);
    clearHotkeyOverride();
}

void HydrocapMainWindow::applyState(port::HydrocapSessionState state)
{
    if (m_quickCaptureBar) {
        m_quickCaptureBar->hide();
    }
    if (state == port::HydrocapSessionState::Recording && m_clickHighlightCheck->isChecked()
        && (!(m_advancedMode || m_inheritFullSources) || !sourceHidden(SourceKind::Click))
        && m_showClickHighlightOnScreen) {
        if (!m_clickOverlay) {
            m_clickOverlay = std::make_unique<HydrocapClickOverlay>(m_clickHotspot);
        }
        m_clickOverlay->start(clickRingStyle(m_clickRadiusSpin->value(), m_clickHighlightWidth,
            m_clickDurationSpin->value(), m_clickColor, m_clickShadowColor));
    } else if (m_clickOverlay) {
        m_clickOverlay->stop();
    }
    // 文案必须在这里逐条写 tr()：lupdate 只认字面量实参，放进静态表就抽不出来。
    switch (state) {
    case port::HydrocapSessionState::Idle: m_stateText->setText(tr("就绪")); break;
    case port::HydrocapSessionState::Preparing: m_stateText->setText(tr("正在准备…")); break;
    case port::HydrocapSessionState::Recording: m_stateText->setText(tr("正在录制")); break;
    case port::HydrocapSessionState::Paused: m_stateText->setText(tr("已暂停")); break;
    case port::HydrocapSessionState::Finalizing: m_stateText->setText(tr("正在保存…")); break;
    case port::HydrocapSessionState::Completed: m_stateText->setText(tr("已完成")); break;
    case port::HydrocapSessionState::Failed: m_stateText->setText(tr("失败")); break;
    }

    m_stateDot->setStyleSheet(
        QStringLiteral("background:%1;border-radius:7px;").arg(QString::fromUtf8(stateColor(state))));

    const bool busy = state == port::HydrocapSessionState::Preparing
                      || state == port::HydrocapSessionState::Recording
                      || state == port::HydrocapSessionState::Paused
                      || state == port::HydrocapSessionState::Finalizing;
    // 倒计时期间也要锁住目标与参数：它们决定这一轮到底录哪块区域。目标已经
    // 通过 applyState() 在倒计时开始时固定，之后不再轮询重算。
    const bool editable = !busy && !m_teardownPending && !m_countdownTimer.isActive();
    if (!editable) {
        setPreviewDrawingEditing(false);
    }

    // `Completed` 只说明内核收完尾了，不代表控制器能接下一次录制：这条状态事件先于
    // `finished` 入队，此刻保存线程还没 join、录制锁还攥在控制器手里。这时放开"开始"，
    // 用户点下去只会撞出"上一次录制还在保存，请稍候"，紧接着又跳出一条"已保存"。
    // 所以能不能开始由 m_teardownPending 决定，只有 finished / failed 才把它清掉。
    //
    // 主按钮一钮两用：空闲时是"开始录制"，倒计时/录制/暂停/保存时是"停止"。
    // 暂停按钮只在录制/暂停时出现，空闲时不占位置。
    const bool countingDown = m_countdownTimer.isActive();
    const bool stopMode = countingDown || state == port::HydrocapSessionState::Preparing
                          || state == port::HydrocapSessionState::Recording
                          || state == port::HydrocapSessionState::Paused
                          || state == port::HydrocapSessionState::Finalizing;
    const bool canPause = state == port::HydrocapSessionState::Recording
                          || state == port::HydrocapSessionState::Paused;
    setPrimaryStopMode(stopMode);
    if (countingDown) {
        m_startButton->setEnabled(true);
    } else if (stopMode) {
        // 保存/准备阶段不再接受第二次停止；真正在录或暂停时主按钮负责停止。
        m_startButton->setEnabled(state == port::HydrocapSessionState::Recording
                                  || state == port::HydrocapSessionState::Paused);
    } else {
        m_startButton->setEnabled(editable);
    }
    m_pauseButton->setVisible(canPause);
    m_pauseButton->setEnabled(canPause);
    const bool paused = state == port::HydrocapSessionState::Paused;
    m_pauseButton->setToolTip(paused ? tr("继续录制") : tr("暂停录制"));
    m_pauseButton->setAccessibleName(m_pauseButton->toolTip());
    m_pauseButton->setIcon(icon(paused ? HydrocapIcon::Play : HydrocapIcon::Pause));

    // 录制期间参数与目标都锁住：它们只在 create() 时被读一次，改了也不会生效，
    // 让它可编辑只会让人以为"改了就能用"。
    for (QWidget* widget :
         {static_cast<QWidget*>(m_directoryEdit), static_cast<QWidget*>(m_browseButton),
          static_cast<QWidget*>(m_targetCombo),
          static_cast<QWidget*>(m_refreshTargetsButton), static_cast<QWidget*>(m_fpsCombo),
          static_cast<QWidget*>(m_qualityCombo), static_cast<QWidget*>(m_audioModeCombo),
          static_cast<QWidget*>(m_containerCombo), static_cast<QWidget*>(m_templateEdit),
          static_cast<QWidget*>(m_resolutionRow),
          static_cast<QWidget*>(m_settingsButton), static_cast<QWidget*>(m_modeButton)}) {
        widget->setEnabled(editable);
    }
    // "选择"按钮的可用性由录制模式决定（整屏禁用），不能跟其它控件一起统一放开；
    // 录制/保存期间再加一层总闸。
    updateTargetModeUi();
    if (!editable) {
        m_selectButton->setEnabled(false);
    }
    m_bitrateSpin->setEnabled(editable && m_qualityCombo->currentIndex() == g_customQualityLevel);
    m_volumeSlider->setEnabled(editable);
    m_audioDeviceCombo->setEnabled(
        editable && static_cast<HydrocapAudioMode>(m_audioModeCombo->currentData().toInt())
                        != HydrocapAudioMode::None);
    m_audioDevice2Combo->setEnabled(
        editable && static_cast<HydrocapAudioMode>(m_audioModeCombo->currentData().toInt())
                        == HydrocapAudioMode::Mix);
    // 录制中不让人打开录制历史/播放器：播放器窗口本身会出现在录制画面里。
    m_recordingListButton->setEnabled(editable);
    m_editorButton->setEnabled(editable);
    m_sourcesDock->widget()->setEnabled(editable);

    // 截图随时可点：它走的是独立的抓帧路径，不占录制锁。只有保存那一小段关掉，
    // 免得和重新发布产物抢同一块屏幕的拷贝。
    m_screenshotButton->setEnabled(!m_teardownPending);

    switch (state) {
    case port::HydrocapSessionState::Recording:
        setWindowTitle(tr("hydrocap — 正在录制"));
        break;
    case port::HydrocapSessionState::Paused:
        setWindowTitle(tr("hydrocap — 已暂停"));
        break;
    default:
        setWindowTitle(tr("hydrocap — 屏幕录制"));
        break;
    }
}

void HydrocapMainWindow::setMetricsText(const QString& text)
{
    m_metricsLabel->setText(text);
    m_metricsLabel->setVisible(!text.isEmpty());
}

void HydrocapMainWindow::setHint(const QString& text)
{
    m_hintLabel->setText(text);
    m_hintLabel->setVisible(!text.isEmpty());
}

QString HydrocapMainWindow::outputDirectory() const
{
    const QString text = m_directoryEdit->text().trimmed();
    return text.isEmpty() ? defaultOutputDirectory() : text;
}

void HydrocapMainWindow::updateResolutionHint()
{
    QString base;
    if (m_captureMode == CaptureMode::Window) {
        if (m_windowId.isEmpty()) {
            base = tr("窗口（未选择）");
        } else {
            const QString title = QString::fromStdString(
                windowTitleOf(reinterpret_cast<void*>(static_cast<std::uintptr_t>(
                    m_windowId.toULongLong()))));
            base = title.isEmpty() ? tr("窗口（已失效，点击「选择」重新选择）")
                                   : tr("窗口 %1").arg(title);
        }
    } else if (m_captureMode == CaptureMode::Region) {
        base = m_region.isEmpty() ? tr("区域（未框选）")
                                  : tr("区域 %1 × %2").arg(m_region.width()).arg(m_region.height());
    } else {
        const QString id = m_targetCombo->currentData().toString();
        for (const port::HydrocapDeviceInfo& device : m_videoDevices) {
            if (QString::fromStdString(device.id) == id) {
                base = tr("整屏 %1 × %2").arg(device.width).arg(device.height);
                break;
            }
        }
        if (base.isEmpty()) {
            base = tr("跟随所选显示器");
        }
    }

    // 输出分辨率与采集尺寸分开写：用户选 1920×1080 时，采集仍是整屏/区域，
    // 只是会话层会插一个缩放处理器。把两者混成一句话最容易让人以为"采集变小了"。
    const int outWidth = m_resolutionRow != nullptr ? m_resolutionRow->resolutionWidth() : 0;
    const int outHeight = m_resolutionRow != nullptr ? m_resolutionRow->resolutionHeight() : 0;
    if (outWidth > 0 && outHeight > 0) {
        base = tr("%1 → 输出 %2 × %3").arg(base).arg(outWidth).arg(outHeight);
    } else {
        base = tr("%1（原始输出）").arg(base);
    }
    m_resolutionLabel->setText(base);
    m_resolutionLabel->setToolTip(base);
}

HydrocapRecordingSettings HydrocapMainWindow::collectSettings() const
{
    HydrocapRecordingSettings settings;

    // 录制模式三选一：整屏（当前显示器）/ 区域 / 窗口。只有当前模式那一项进配置，
    // 另外两项清空——配置文件里不能同时出现 windowId 和 regionEnabled。
    const bool windowMode = m_captureMode == CaptureMode::Window;
    const bool regionMode = m_captureMode == CaptureMode::Region;
    settings.windowId = windowMode ? m_windowId : QString();
    settings.regionEnabled = regionMode && !m_region.isEmpty();
    settings.region = settings.regionEnabled ? m_region : QRect();
    settings.regionFrameVisible = m_regionFrameVisible;
    settings.videoDeviceId = (windowMode || regionMode)
                                 ? QString()
                                 : m_targetCombo->currentData().toString();

    settings.frameRate = m_fpsCombo->currentData().toInt();
    settings.resolutionWidth = m_resolutionRow->resolutionWidth();
    settings.resolutionHeight = m_resolutionRow->resolutionHeight();
    settings.quality = m_qualityCombo->currentData().toInt(); // 项数据就是 CRF，见 buildUi()
    settings.bitrateKbps = m_bitrateSpin->value();
    settings.queueMemoryLimitMb = m_queueMemoryLimitMb;
    settings.drawCursor = m_cursorCheck->isChecked();
    settings.captureBackend = static_cast<config::HydrocapCaptureBackend>(
        m_backendCombo->currentData().toInt());
    settings.encoderPreference = static_cast<port::HydrocapEncoderPreference>(
        m_encoderCombo->currentData().toInt());
    settings.recordInputActivity = m_recordInputActivity;
    settings.clickHighlight = m_clickHighlightCheck->isChecked();
    settings.showClickHighlightOnScreen = m_showClickHighlightOnScreen;
    settings.clickHighlightRadius = m_clickRadiusSpin->value();
    settings.clickHighlightWidth = m_clickHighlightWidth;
    settings.clickHighlightDurationMs = m_clickDurationSpin->value();
    settings.clickHighlightColor = m_clickColor;
    settings.clickHighlightShadowColor = m_clickShadowColor;

    settings.audioMode = static_cast<HydrocapAudioMode>(m_audioModeCombo->currentData().toInt());
    settings.audioDeviceId = m_audioDeviceCombo->currentData().toString();
    settings.audioDeviceId2 = m_audioDevice2Combo->currentData().toString();
    settings.volume = m_volumeSlider->value() / 100.0;

    settings.directory = outputDirectory();
    settings.screenshotShortcut = m_screenshotShortcut;
    settings.recordingShortcut = m_recordingShortcut;
    settings.inputActivityShortcut = m_inputActivityShortcut;
    settings.nameTemplate = m_templateEdit->text();
    settings.container = m_containerCombo->currentData().toString();
    settings.countdownSeconds = m_countdownCombo->currentData().toInt();
    settings.countdownBackground = m_countdownBackground;
    settings.minimizeMode = m_minimizeMode;
    settings.closeToTray = m_closeToTray;
    settings.advancedMode = m_advancedMode;
    settings.inheritFullSources = m_inheritFullSources;
    settings.fullHiddenSources = m_hiddenSources;
    settings.fullLockedSources = m_lockedSources;
    settings.fullScreenPlacement = m_screenPlacement;
    settings.previewSnapping = m_previewSnapping;
    settings.previewOverlapSnapping = m_previewOverlapSnapping;
    settings.previewBackend = m_previewBackend;
    for (const auto& layer : m_sourceLayers) {
        const QString type = sourceKindKey(layer.kind);
        settings.fullSourceLayers << type
                                  << layer.value;
        settings.fullSourcePositions << (layer.position
            ? QStringLiteral("%1,%2").arg(layer.position->x(), 0, 'g', 16)
                                      .arg(layer.position->y(), 0, 'g', 16)
            : QString());
        QJsonObject properties{
            {QStringLiteral("name"), layer.name},
            {QStringLiteral("scale"), layer.scale},
            {QStringLiteral("rotation"), layer.rotation},
            {QStringLiteral("hidden"), layer.hidden},
            {QStringLiteral("locked"), layer.locked},
        };
        if (layer.appearance != HydrocapSourceAppearance{}) {
            properties.insert(QStringLiteral("appearance"), saveAppearance(layer.appearance));
        }
        if (layer.drawingLocked) {
            properties.insert(QStringLiteral("drawingLocked"), true);
        }
        if (!layer.id.isEmpty()) {
            properties.insert(QStringLiteral("id"), layer.id);
        }
        if (layer.kind == SourceKind::Text) {
            properties.insert(QStringLiteral("font"), layer.fontFamily);
            properties.insert(QStringLiteral("color"), layer.textColor.name(QColor::HexRgb));
            properties.insert(QStringLiteral("bold"), layer.bold);
            properties.insert(QStringLiteral("background"), layer.textBackground);
        }
        settings.fullSourceProperties
            << QString::fromUtf8(QJsonDocument(properties).toJson(QJsonDocument::Compact));
    }
    settings.fullScreenEnabled = m_screenSourceEnabled;
    settings.fullSourceOrder = sourceOrderTokens();
    settings.fullDrawingEnabled = m_previewDrawingEnabled;
    if (m_previewDrawingEnabled && m_previewDrawing) {
        settings.fullDrawingStrokes = m_drawingEditLayer >= 0
            ? m_savedPrimaryDrawing : encodeDrawing(m_previewDrawing->snapshot());
    }
    settings.floatingBarHighBand = m_floatingBarHighBand;
    settings.cameraEnabled = m_cameraEnabled;
    settings.cameraDeviceId = m_cameraDeviceId;
    settings.cameraCorner = m_cameraOptions.corner;
    settings.cameraScale = m_cameraOptions.scale;
    settings.cameraPreview = m_cameraPreview;
    settings.cameraClickThrough = m_cameraClickThrough;
    settings.cameraHasRect = m_cameraOptions.hasCustomRect;
    settings.cameraRectX = m_cameraOptions.rectX;
    settings.cameraRectY = m_cameraOptions.rectY;
    settings.cameraRectWidth = m_cameraOptions.rectWidth;
    settings.cameraMargin = m_cameraMargin;
    settings.cameraMirror = m_cameraOptions.mirror;

    return settings;
}

HydrocapRecordingSettings HydrocapMainWindow::effectiveRecordingSettings() const
{
    auto settings = collectSettings();
    if (m_hotkeyOverrideActive && m_hotkeyRecordMode != HotkeyRecordMode::CurrentConfig) {
        // 快捷键工具栏直接选全屏/区域/窗口：只对本次录制生效，不继承主界面的完整来源配置，
        // 也不修改主界面配置；只有"使用当前配置"才走主界面那一套。
        if (m_hotkeyRecordMode == HotkeyRecordMode::Region && !m_hotkeyRegion.isEmpty()) {
            settings.windowId.clear();
            settings.regionEnabled = true;
            settings.region = m_hotkeyRegion;
            settings.videoDeviceId.clear();
        } else if (m_hotkeyRecordMode == HotkeyRecordMode::Window
                   && !m_hotkeyWindowId.isEmpty()) {
            settings.windowId = m_hotkeyWindowId;
            settings.regionEnabled = false;
            settings.region = QRect();
            settings.videoDeviceId.clear();
        } else {
            settings.windowId.clear();
            settings.regionEnabled = false;
            settings.region = QRect();
            settings.videoDeviceId = QStringLiteral("monitor:%1").arg(m_hotkeyScreenIndex);
        }
        return settings;
    }
    if (!m_advancedMode && !m_inheritFullSources) {
        return settings;
    }
    settings.drawCursor &= !sourceKindHidden(SourceKind::Cursor);
    settings.clickHighlight &= !sourceKindHidden(SourceKind::Click);
    const bool microphone = !sourceKindHidden(SourceKind::Microphone);
    const bool systemAudio = !sourceKindHidden(SourceKind::SystemAudio);
    if (settings.audioMode == HydrocapAudioMode::Mix) {
        if (!microphone && systemAudio) {
            settings.audioMode = HydrocapAudioMode::System;
            settings.audioDeviceId = settings.audioDeviceId2;
        } else if (microphone && !systemAudio) {
            settings.audioMode = HydrocapAudioMode::Microphone;
        } else if (!microphone && !systemAudio) {
            settings.audioMode = HydrocapAudioMode::None;
        }
    } else if ((settings.audioMode == HydrocapAudioMode::Microphone && !microphone)
               || (settings.audioMode == HydrocapAudioMode::System && !systemAudio)) {
        settings.audioMode = HydrocapAudioMode::None;
    }
    return settings;
}

bool HydrocapMainWindow::recordingClickEnabled() const
{
    return currentVideoTrack().clickHighlight
        || (!m_hotkeyOverrideActive && (m_advancedMode || m_inheritFullSources)
            && std::any_of(m_sourceLayers.cbegin(), m_sourceLayers.cend(), [this](const auto& layer) {
                if (layer.kind != SourceKind::Click || layer.hidden) {
                    return false;
                }
                const auto config = sourceLayerConfig(layer);
                const auto target = config.value(QStringLiteral("screenSource")).toString();
                return !target.isEmpty() && config.value(QStringLiteral("buttonMask")).toInt(7) != 0
                    && std::any_of(m_sourceLayers.cbegin(), m_sourceLayers.cend(), [&](const auto& screen) {
                        return screen.kind == SourceKind::Screen && !screen.hidden && screen.id == target;
                    });
            }));
}

void HydrocapMainWindow::applySourceInputEffects(config::HydrocapVideoTrackConfig& video,
                                                const SourceLayer* screen) const
{
    const bool anchor = screen == screenInputLayer();
    video.drawCursor &= anchor;
    video.clickHighlight &= anchor;
    std::vector<config::HydrocapCursorConfig> cursorEffects;
    for (const auto& layer : m_sourceLayers) {
        if ((layer.kind != SourceKind::Click && layer.kind != SourceKind::Cursor) || layer.hidden) {
            continue;
        }
        const QJsonObject extra = sourceLayerConfig(layer);
        const auto target = extra.value(QStringLiteral("screenSource")).toString();
        if (!screen || target.isEmpty() || target != screen->id) {
            continue;
        }
        const int offsetX = std::clamp(extra.value(QStringLiteral("offsetX")).toInt(), -4096, 4096);
        const int offsetY = std::clamp(extra.value(QStringLiteral("offsetY")).toInt(), -4096, 4096);
        if (layer.kind == SourceKind::Cursor) {
            video.drawCursor = true;
            cursorEffects.push_back({static_cast<unsigned>(std::clamp(extra.value(QStringLiteral("style")).toInt(), 0, 2)),
                std::clamp(extra.value(QStringLiteral("scale")).toDouble(1), 0.25, 4.0), offsetX, offsetY});
            continue;
        }
        config::HydrocapClickHighlightConfig highlight;
        highlight.enabled = true;
        highlight.radius = static_cast<std::uint32_t>(
            std::clamp(extra.value(QStringLiteral("radius")).toInt(36), 1, 200));
        highlight.width = static_cast<std::uint32_t>(
            std::clamp(extra.value(QStringLiteral("width")).toInt(0), 0, 60));
        highlight.durationMs = static_cast<std::uint32_t>(
            std::clamp(extra.value(QStringLiteral("durationMs")).toInt(500), 50, 5000));
        QColor color(extra.value(QStringLiteral("color")).toString());
        if (!color.isValid()) color = QColor(Qt::white);
        QColor shadow(extra.value(QStringLiteral("shadow")).toString());
        if (!shadow.isValid()) shadow = QColor(Qt::black);
        highlight.red = static_cast<std::uint8_t>(color.red());
        highlight.green = static_cast<std::uint8_t>(color.green());
        highlight.blue = static_cast<std::uint8_t>(color.blue());
        highlight.shadowRed = static_cast<std::uint8_t>(shadow.red());
        highlight.shadowGreen = static_cast<std::uint8_t>(shadow.green());
        highlight.shadowBlue = static_cast<std::uint8_t>(shadow.blue());
        highlight.buttonMask = static_cast<std::uint8_t>(extra.value(QStringLiteral("buttonMask")).toInt(7) & 7);
        const QColor right(extra.value(QStringLiteral("rightColor")).toString());
        const QColor middle(extra.value(QStringLiteral("middleColor")).toString());
        if (right.isValid()) highlight.rightColor = right.rgb() & 0xffffff;
        if (middle.isValid()) highlight.middleColor = middle.rgb() & 0xffffff;
        highlight.offsetX = offsetX;
        highlight.offsetY = offsetY;
        if (highlight.buttonMask != 0) {
            video.extraClickHighlights.push_back(highlight);
        }
    }
    if (std::any_of(cursorEffects.cbegin(), cursorEffects.cend(), [](const auto& cursor) {
            return cursor != config::HydrocapCursorConfig{};
        })) {
        video.cursorEffects = std::move(cursorEffects);
    }
}

config::HydrocapRecordingConfig HydrocapMainWindow::makeConfig() const
{
    const bool hotkeySimple = m_hotkeyOverrideActive
        && m_hotkeyRecordMode != HotkeyRecordMode::CurrentConfig;
    const bool fullSources = !hotkeySimple && (m_advancedMode || m_inheritFullSources);
    config::HydrocapRecordingConfig config = effectiveRecordingSettings().toConfig();
    if (fullSources) {
        config.video = currentVideoTrack();
        for (const auto& layer : m_sourceLayers) {
            if ((layer.kind == SourceKind::Microphone || layer.kind == SourceKind::SystemAudio)
                && !layer.hidden) {
                const QJsonObject extra = sourceLayerConfig(layer);
                if (extra.value(QStringLiteral("muted")).toBool()) {
                    continue;
                }
                config::HydrocapAudioTrackConfig track;
                track.enabled = true;
                track.loopback = layer.kind == SourceKind::SystemAudio;
                applyAudioSelection(track, extra.value(QStringLiteral("deviceId")).toString(),
                                    extra.value(QStringLiteral("processPath")).toString());
                track.volume = std::clamp(extra.value(QStringLiteral("volume")).toDouble(1.0), 0.0, 2.0);
                track.format = config.audio.format;
                if (!config.audio.enabled) {
                    config.audio = track;
                } else {
                    config.extraAudioTracks.push_back(std::move(track));
                }
            }
        }
    }
    if (m_processorChain == nullptr) {
        // 处理器链在 prepare 之前建一次：倒计时期间用户就能打开标注，等 start 再建
        // 就晚了——会话在 prepare 时已经把 overlay 收下了。
        std::vector<std::shared_ptr<port::IHydrocapVideoProcessor>> processors;
        struct RecordingLayerStage {
            std::size_t index;
            QList<HydrocapSourceLayerVisual> layers;
            std::shared_ptr<QList<bool>> mask;
            std::shared_ptr<QRegion> opaqueAbove;
            bool uncertain;
        };
        std::vector<RecordingLayerStage> composition;
        const auto addComposition = [&](std::shared_ptr<port::IHydrocapVideoProcessor> processor,
                                        QList<HydrocapSourceLayerVisual> layers = {}, bool uncertain = false,
                                        std::shared_ptr<QList<bool>> mask = {},
                                        std::shared_ptr<QRegion> opaqueAbove = {}) {
            composition.push_back({processors.size(), std::move(layers), std::move(mask), std::move(opaqueAbove), uncertain});
            processors.push_back(std::move(processor));
        };
        const auto addCameraComposition = [&](const std::shared_ptr<HydrocapCameraOverlay>& camera) {
            const auto opaqueAbove = std::make_shared<QRegion>();
            addComposition(makeCameraComposition(camera, opaqueAbove), {}, true, {}, opaqueAbove);
        };
        const bool screenVisible = !sourceHidden(SourceKind::Screen);
        const QList<SourceSpec> specs = fullSources ? sourceSpecs() : QList<SourceSpec>{};
        qsizetype directScreen = -2;
        qsizetype capturePlacementScreen = -2;
        const char* directReason = !fullSources ? "simple-mode" : specs.isEmpty()
            ? "no-sources" : "bottom-layer-is-not-screen";
        QRectF bottomScreenRect;
        if (!specs.isEmpty() && specs.front().kind == SourceKind::Screen) {
            const auto index = specs.front().layer;
            if (index < 0) {
                bottomScreenRect = m_screenPlacement;
                if (!screenVisible) {
                    directReason = "screen-hidden";
                } else if (bottomScreenRect != QRectF(0, 0, 1, 1)) {
                    directReason = "placement-does-not-fill-canvas";
                    capturePlacementScreen = -1;
                } else {
                    directScreen = -1;
                    directReason = "full-canvas-bottom-screen";
                }
            } else {
                const auto visual = sourceVisual(m_sourceLayers[index]);
                const auto base = visual.canvasPlacement.value_or(QRectF());
                bottomScreenRect = QRectF(visual.position.value_or(base.topLeft()), base.size() * visual.scale);
                if (!visual.visible) {
                    directReason = "screen-hidden";
                } else if (!visual.sharedCapture) {
                    directReason = "separate-screen-capture";
                } else if (visual.rotation != 0) {
                    directReason = "screen-rotation";
                } else if (visual.appearance.opacity != 1) {
                    directReason = "screen-opacity";
                } else if (bottomScreenRect != QRectF(0, 0, 1, 1)) {
                    directReason = "placement-does-not-fill-canvas";
                    if (visual.appearance.crop == QRectF(0, 0, 1, 1)
                        && visual.appearance.fit == HydrocapImageFit::Stretch) {
                        capturePlacementScreen = index;
                    }
                } else if (visual.appearance.crop != QRectF(0, 0, 1, 1)) {
                    directReason = "screen-crop";
                } else if (visual.appearance.fit != HydrocapImageFit::Stretch) {
                    directReason = "screen-fit-mode";
                } else {
                    directScreen = index;
                    directReason = "full-canvas-bottom-screen";
                }
            }
        }
        const bool screenFillsBase = directScreen != -2;
        if (qEnvironmentVariableIsSet("HYDROCAP_PROFILE")) {
            logging::log(logging::Level::Info, "profile.recording-chain",
                         "direct_screen={} reason={} bottom_screen_rect=({:.17g},{:.17g},{:.17g},{:.17g})",
                         screenFillsBase, directReason, bottomScreenRect.x(), bottomScreenRect.y(),
                         bottomScreenRect.width(), bottomScreenRect.height());
        }
        const bool hasScreenCopies = std::any_of(specs.cbegin(), specs.cend(), [&](const SourceSpec& spec) {
            return spec.kind == SourceKind::Screen && spec.layer >= 0
                && spec.layer != directScreen && spec.layer != capturePlacementScreen
                && !m_sourceLayers[spec.layer].hidden && screenSourceMatchesInput(m_sourceLayers[spec.layer]);
        });
        m_recordingCapturePlacement.reset();
        m_recordingCaptureVisible = {};
        std::optional<std::size_t> capturePlacementStage;
        if (capturePlacementScreen != -2 && !hasScreenCopies && config.video.windowId.empty()
            && !bottomScreenRect.isEmpty()) {
            m_recordingCapturePlacement = config::HydrocapCanvasPlacement{
                bottomScreenRect.x(), bottomScreenRect.y(), bottomScreenRect.width(), bottomScreenRect.height()};
        }
        std::shared_ptr<HydrocapScreenSnapshot> screenSnapshot;
        if (fullSources && (!screenFillsBase || hasScreenCopies)) {
            screenSnapshot = std::make_shared<HydrocapScreenSnapshot>();
            processors.push_back(makeScreenSnapshot(screenSnapshot));
        }
        // 默认屏幕铺满底层时，直接用采集帧作画布，不逐像素混合一张随即被覆盖的黑底。
        // 缩小、隐藏或移到上层的屏幕仍按原有的来源顺序合成。
        if (fullSources && !screenFillsBase) {
            processors.push_back(makeSourceLayers({}, true));
        }
        syncCameraSources(fullSources);
        // 按来源列表顺序叠放：越靠前的来源越先绘制（在底部），预览与录制保持一致。
        QList<HydrocapSourceLayerVisual> pendingVisuals;
        const auto flushVisuals = [&addComposition, &pendingVisuals] {
            if (!pendingVisuals.isEmpty()) {
                auto mask = std::make_shared<QList<bool>>();
                addComposition(makeSourceLayers(pendingVisuals, false, mask), pendingVisuals, false, mask);
                pendingVisuals.clear();
            }
        };
        const auto pushDrawing = [&addComposition, &flushVisuals](QStringList strokes) {
            if (strokes.isEmpty()) {
                return;
            }
            flushVisuals();
            auto drawing = std::make_shared<HydrocapAnnotationOverlay>();
            drawing->replaceStrokes(decodeDrawing(strokes));
            drawing->setCompositing(true);
            addComposition(std::move(drawing));
        };
        if (fullSources) {
            if (specs.isEmpty()) {
                for (qsizetype index = 0; index < m_sourceLayers.size(); ++index) {
                    const auto& layer = m_sourceLayers[index];
                    if (!layer.hidden && sourceIsLayerKind(layer.kind)
                        && layer.kind != SourceKind::Screen) {
                        pendingVisuals.append(sourceVisual(layer));
                    }
                }
            }
            for (const auto& spec : specs) {
                if (spec.layer >= 0) {
                    if (spec.layer >= m_sourceLayers.size()) {
                        continue;
                    }
                    const auto& layer = m_sourceLayers[spec.layer];
                    if (layer.hidden) {
                        continue;
                    }
                    if (layer.kind == SourceKind::Screen) {
                        if (spec.layer == directScreen) {
                            continue;
                        }
                        auto visual = sourceVisual(layer);
                        if (visual.sharedCapture && screenSnapshot) {
                            flushVisuals();
                            if (m_recordingCapturePlacement && spec.layer == capturePlacementScreen) {
                                capturePlacementStage = processors.size();
                            }
                            addComposition(makeScreenLayerBlit(screenSnapshot, visual), {visual});
                        } else {
                            const auto feed = std::find_if(m_screenSources.cbegin(), m_screenSources.cend(),
                                [&](const auto& entry) { return entry.first == spec.layer; });
                            if (feed != m_screenSources.cend()) {
                                flushVisuals();
                                auto footprint = visual;
                                footprint.sharedCapture = true;
                                addComposition(makeLiveScreenLayer(visual,
                                    [source = feed->second] { return source->latest(); }),
                                    footprint.canvasPlacement ? QList<HydrocapSourceLayerVisual>{footprint}
                                                              : QList<HydrocapSourceLayerVisual>{}, true);
                            }
                        }
                        continue;
                    }
                    if (sourceIsLayerKind(layer.kind)) {
                        pendingVisuals.append(sourceVisual(layer));
                        continue;
                    }
                    if (layer.kind == SourceKind::Camera) {
                        const auto camera = std::find_if(m_extraCameras.begin(), m_extraCameras.end(),
                            [&](const ExtraCamera& entry) { return entry.layer == spec.layer; });
                        if (camera != m_extraCameras.end() && camera->overlay != nullptr) {
                            flushVisuals();
                            addCameraComposition(camera->overlay);
                        }
                    } else if (layer.kind == SourceKind::Drawing) {
                        if (layer.position || layer.scale != 1.0 || layer.rotation != 0.0
                            || layer.appearance.opacity != 1.0) {
                            pendingVisuals.append(sourceVisual(layer));
                            continue;
                        }
                        QStringList strokes;
                        for (const auto& value :
                             sourceLayerConfig(layer).value(QStringLiteral("strokes")).toArray()) {
                            strokes.append(value.toString());
                        }
                        pushDrawing(std::move(strokes));
                    }
                } else if (spec.kind == SourceKind::Screen) {
                    if (!screenFillsBase && screenVisible && screenSnapshot != nullptr
                        && !m_screenPlacement.isEmpty()) {
                        flushVisuals();
                        if (m_recordingCapturePlacement && capturePlacementScreen == -1) {
                            capturePlacementStage = processors.size();
                        }
                        HydrocapSourceLayerVisual screen;
                        screen.sharedCapture = true;
                        screen.canvasPlacement = m_screenPlacement;
                        addComposition(makeScreenBlit(screenSnapshot, m_screenPlacement), {screen});
                    }
                } else if (spec.kind == SourceKind::Camera) {
                    if (m_cameraEnabled && m_camera != nullptr
                        && !sourceHidden(SourceKind::Camera)) {
                        flushVisuals();
                        addCameraComposition(m_camera);
                    }
                } else if (spec.kind == SourceKind::Drawing) {
                    if (m_previewDrawingEnabled && m_previewDrawing != nullptr
                        && !sourceHidden(SourceKind::Drawing)
                        && m_previewDrawing->hasStrokes()) {
                        pushDrawing(encodeDrawing(m_previewDrawing->snapshot()));
                    }
                }
            }
        }
        flushVisuals();
        if (m_annotation != nullptr) {
            // 即使此刻没开标注也挂上：录制中随时可以点“标”，链里没有它就画不进画面。
            processors.push_back(m_annotation);
        }
        // 截帧取样点总是放在最后：它记下的是最终送编码的那一帧，截图与成片才一致。
        if (m_frameTap == nullptr) {
            m_frameTap = std::make_shared<HydrocapFrameTap>();
        }
        processors.push_back(m_frameTap);
        const auto count = processors.size();
        auto plan = [composition = std::move(composition), count](int width, int height, bool updateMasks) {
            const QSize size(width, height);
            const QRect canvas(QPoint(), size);
            QList<HydrocapLayerFootprint> footprints;
            for (const auto& stage : composition) {
                if (stage.layers.isEmpty()) {
                    footprints.append({{}, {}, false});
                    continue;
                }
                const auto rects = sourceLayerRects(size, stage.layers);
                for (qsizetype i = 0; i < stage.layers.size(); ++i) {
                    const auto& layer = stage.layers[i];
                    auto footprint = sourceLayerFootprint(layer, rects[i], layer.sharedCapture ? size : QSize());
                    if (stage.uncertain) {
                        footprint.opaque = QRegion();
                        footprint.extent = sourceLayerTransform(rects[i], layer.rotation)
                            .mapRect(QRectF(rects[i])).toAlignedRect();
                    }
                    footprints.append(footprint);
                }
            }
            QList<QRegion> above;
            const auto visible = visibleCompositionLayers(canvas, footprints, updateMasks ? &above : nullptr);
            std::vector<bool> stages(count, true);
            qsizetype first = 0;
            for (const auto& stage : composition) {
                const auto length = std::max(qsizetype{1}, stage.layers.size());
                const auto last = first + length;
                if (updateMasks && stage.mask) *stage.mask = visible.sliced(first, length);
                if (updateMasks && stage.opaqueAbove) *stage.opaqueAbove = above[first];
                stages[stage.index] = std::any_of(visible.cbegin() + first, visible.cbegin() + last,
                                                  [](bool keep) { return keep; });
                first = last;
            }
            return stages;
        };
        if (capturePlacementStage) {
            const bool outsideCanvas = !bottomScreenRect.intersects(QRectF(0, 0, 1, 1));
            m_recordingCaptureVisible = [plan, index = *capturePlacementStage, outsideCanvas](int width, int height) {
                if (outsideCanvas) return true; // WGC 直接复用黑帧，不抓取屏幕像素。
                const auto stages = plan(width, height, false);
                return static_cast<bool>(stages[index]);
            };
        }
        m_processorChain = std::make_shared<HydrocapVideoProcessorChain>(std::move(processors),
            [plan = std::move(plan)](int width, int height) { return plan(width, height, true); });
    }
    if (m_processorChain != nullptr) {
        config.videoOverlay = m_processorChain;
        config.video.captureCanvasPlacement = m_recordingCapturePlacement;
        config.video.captureCanvasVisible = m_recordingCaptureVisible;
    }
    return config;
}

config::HydrocapVideoTrackConfig HydrocapMainWindow::currentVideoTrack() const
{
    // 复用同一张映射表：预览/截图与录制看到的必须是同一个目标，否则"预览里是对的、
    // 录出来是另一块屏"这种问题根本查不出来。
    auto video = effectiveRecordingSettings().toConfig().video;
    const auto* source = screenInputLayer();
    if (source) {
        applyScreenTarget(video, sourceLayerConfig(*source));
    }
    if (!m_hotkeyOverrideActive && (m_advancedMode || m_inheritFullSources)) {
        applySourceInputEffects(video, source);
    }
    return video;
}

const HydrocapMainWindow::SourceLayer* HydrocapMainWindow::screenInputLayer() const
{
    if (m_hotkeyOverrideActive || (!m_advancedMode && !m_inheritFullSources)) {
        return nullptr;
    }
    const auto source = std::find_if(m_sourceLayers.cbegin(), m_sourceLayers.cend(),
        [](const SourceLayer& layer) {
            return layer.kind == SourceKind::Screen && !layer.hidden && !layer.value.isEmpty();
        });
    return source == m_sourceLayers.cend() ? nullptr : &*source;
}

void HydrocapMainWindow::closeEvent(QCloseEvent* event)
{
    // 默认行为：关闭主窗口只是收进托盘，录制/定时器/后台准备都继续。
    // 真正退出（托盘菜单走 quitApplication，或用户在设置里关了关闭到托盘）才完整拆除。
    if (m_closeToTray && !m_quitRequested) {
        (void)persistSettings();
        event->ignore();
        hide();
        return;
    }
    // 准备在后台线程进行，此时拆窗口会让工作线程访问已销毁的控制器；先拒绝关闭。
    if (m_prepareInFlight) {
        setHint(tr("正在准备编码器，请稍候再关闭。"));
        event->ignore();
        return;
    }
    // 倒计时还没结束就关窗：直接取消，不要留下一个还在跑的定时器。
    if (m_countdownTimer.isActive()) {
        m_countdownTimer.stop();
        m_countdownClock.invalidate();
    }
    stopCountdownWindowWatch();
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->finish();
    }
    // 关窗时无论录制有没有正常收尾，摄像头句柄都要放掉：Qt Multimedia 的后端
    // 是进程级的，不 stop 会让下一次启动枚举到一个被自己占着的设备。
    stopCameraOverlay();
    toggleAnnotation(false);

    // 已经确认过停止（点过"停止"，或录制刚失败）就不再问一遍：这一问的措辞是
    // "当前正在录制，停止并退出？"，可用户此刻看到的是"正在保存…"。
    // 判据只能是 m_teardownPending：内核在保存期间的状态是 Finalizing，isBusy() 照样为真。
    if (!m_teardownPending && m_controller->isBusy()) {
        const auto answer = QMessageBox::question(this, tr("正在录制"),
                                                  tr("当前正在录制，停止并退出？"),
                                                  QMessageBox::Yes | QMessageBox::No,
                                                  QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            event->ignore();
            return;
        }
    }

    // 关窗是最后一次能写配置的时机：用户可能只改了参数、一次也没录。
    // 提示行随窗口一起消失，所以这里只能弹框：存不下就意味着这次的参数下次不会在。
    if (!persistSettings()) {
        showBlockingErrorNotice(this, tr("参数未能保存"),
                             tr("本次参数未能写入配置文件：%1\n"
                                "下次启动将恢复为上一次保存的配置。")
                                 .arg(m_settingsStore.lastError()));
    }

    if (m_quickCaptureBar) {
        m_quickCaptureBar->close();
    }
    if (m_independentScreenshot) {
        m_independentScreenshot->close();
    }
    closeAllScreenshotPins();
    // 同步保存：关窗之后没有 UI 线程的活可干了，宁可多等一会儿也要把文件写完。
    m_controller->shutdown();

    if (m_floatingBar != nullptr) {
        m_floatingBar->hide();
    }
    if (m_tray != nullptr) {
        m_tray->hide();
    }
    if (m_regionFrameOverlay != nullptr) {
        m_regionFrameOverlay->hideFrame();
    }
    event->accept();
    // 关闭到托盘被禁用（或来自 quitApplication）时，主窗口关闭就代表整个程序退出；
    // 因为入口把 quitOnLastWindowClosed 关了，这里要显式结束事件循环。
    QCoreApplication::quit();
}

} // namespace hydrocap::gui
