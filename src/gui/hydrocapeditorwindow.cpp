#include "gui/hydrocapeditorwindow.h"

#include "gui/hydrocapeditoranimation.h"
#include "gui/hydrocapeditorcamera.h"
#include "gui/hydrocapeditorexport.h"
#include "gui/hydrocapeditorkeyframelane.h"
#include "gui/hydrocapeditormodel.h"
#include "gui/hydrocapeditorrenderer.h"
#include "gui/hydrocapeditortimeline.h"
#include "gui/hydrocapsubtitledialog.h"
#include "gui/hydrocaperrornotice.h"
#include "gui/hydrocapicons.h"
#include "media/hydrocapmediaengine.h"

#include <QAudioOutput>
#include <QApplication>
#include "hydrocapiconbutton.h"
#include "hydrocapsegmentedbuttons.h"
#include <QCheckBox>
#include <QCloseEvent>
#include <QContextMenuEvent>
#include <QDebug>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QScrollBar>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QWheelEvent>
#include "hydrocapcombobox.h"
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QLineEdit>
#include <QHash>
#include <QImage>
#include <QLinearGradient>
#include <QPixmap>
#include <QQueue>
#include <QRadialGradient>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QAbstractSpinBox>
#include <QDoubleSpinBox>
#include <QDrag>
#include <QDragEnterEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QImageReader>
#include <QKeyEvent>
#include <QKeySequence>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QMediaPlayer>
#include <QMediaMetaData>
#include <QMimeData>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QPushButton>
#include <QPointer>
#include <QStyle>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QSet>
#include <QShortcut>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QVector>
#include <QVideoFrame>
#include <QVideoSink>
#include <QtConcurrentRun>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <variant>

namespace hydrocap::gui {
using namespace hydrocap::gui::editor;

namespace {

using SettingsValue = std::variant<Effect, Clip>;

struct SettingsPane {
    QWidget* widget{};
    QLabel* validation{};
    QDialogButtonBox* buttons{};
    QPushButton* curves{};
    QDoubleSpinBox* trimStart{};
    QDoubleSpinBox* trimEnd{};
    QVector<QWidget*> controls;
    std::array<QDoubleSpinBox*, int(Property::Count)> animatedFields{};
    std::array<QToolButton*, int(Property::Count)> keyButtons{};
    std::function<std::optional<SettingsValue>(int)> read;
};

struct SettingsTarget {
    bool video{false};
    quint64 id{0};
    bool operator==(const SettingsTarget&) const = default;
};

struct AnimatedPropertyEdit {
    double base;
    editor::Channel keys;
};

struct AnimatedSettingsDraft {
    SettingsTarget target;
    std::array<std::optional<AnimatedPropertyEdit>, int(Property::Count)> properties;
};

QVariant settingsControlValue(const QWidget* field)
{
    if (const auto* number = qobject_cast<const QDoubleSpinBox*>(field)) return number->value();
    if (const auto* choice = qobject_cast<const QComboBox*>(field)) return choice->currentIndex();
    if (const auto* check = qobject_cast<const QCheckBox*>(field)) return check->isChecked();
    if (const auto* text = qobject_cast<const QLineEdit*>(field)) return text->text();
    return {};
}

QVariantList settingsValues(const SettingsPane& pane)
{
    QVariantList values;
    for (const auto* control : pane.controls) {
        values.append(settingsControlValue(control));
    }
    return values;
}

void writeSettingsValues(const SettingsPane& pane, const QVariantList& values)
{
    if (values.size() != pane.controls.size()) return;
    for (qsizetype i = 0; i < values.size(); ++i) {
        auto* field = pane.controls.at(i);
        const auto& value = values.at(i);
        if (settingsControlValue(field) == value) continue;
        const QSignalBlocker blocker(field);
        if (auto* number = qobject_cast<QDoubleSpinBox*>(field)) number->setValue(value.toDouble());
        else if (auto* choice = qobject_cast<QComboBox*>(field)) choice->setCurrentIndex(value.toInt());
        else if (auto* check = qobject_cast<QCheckBox*>(field)) check->setChecked(value.toBool());
        else if (auto* text = qobject_cast<QLineEdit*>(field)) text->setText(value.toString());
    }
}

class ModelessSettingsDialog final : public QDialog {
public:
    explicit ModelessSettingsDialog(QWidget* parent)
        : QDialog(parent, Qt::Tool | Qt::WindowCloseButtonHint)
    {
        setObjectName(QStringLiteral("editorSettingsWindow"));
        setWindowModality(Qt::NonModal);
    }
    std::function<bool()> mayClose;

protected:
    void closeEvent(QCloseEvent* event) override
    {
        if (mayClose && !mayClose()) {
            event->ignore();
            return;
        }
        QDialog::closeEvent(event);
    }
};


struct PreviewHandle {
    QPointF position;
    int kind{0}; // 0 = move, 1 = radius
};

class PreviewView final : public QLabel {
public:
    explicit PreviewView(QWidget* parent = nullptr) : QLabel(parent)
    {
        setAlignment(Qt::AlignCenter);
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setToolTip(tr("选中时间线上的效果后，可在预览上拖动调整位置；圆圈、马赛克和闪光效果可拖动圆点调整范围；滚轮调整倍率或范围；双击打开完整属性。"));
    }

    void setHandles(const QVector<PreviewHandle>& values)
    {
        handles = values;
        if (handles.isEmpty()) {
            // 拖动期间刷新预览会先清空再设置控制点，不能因此中断当前拖动。
            if (activeHandle < 0) {
                unsetCursor();
            }
        } else if (activeHandle >= handles.size()) {
            activeHandle = -1;
        }
        update();
    }

    void setCameraGuides(const QRectF& view, const QRectF& tracking)
    {
        cameraFrame = view;
        cameraTracking = tracking;
        update();
    }

    std::function<void(int, const QPointF&)> onPressed;
    std::function<void(const QPointF&)> onMoved;
    std::function<void()> onReleased;
    std::function<void(int)> onWheel;
    std::function<void()> onDoubleClicked;

protected:
    void paintEvent(QPaintEvent* event) override
    {
        QLabel::paintEvent(event);
        if (handles.isEmpty() || pixmap().isNull()) {
            return;
        }
        const QRectF frame = imageRect();
        if (frame.isEmpty()) {
            return;
        }
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const QColor accent = palette().color(QPalette::Highlight);
        if (!cameraFrame.isEmpty()) {
            const auto drawGuide = [&](const QRectF& guide, Qt::PenStyle style) {
                if (!guide.isEmpty()) {
                    painter.setPen(QPen(accent, 1.5, style));
                    painter.setBrush(Qt::NoBrush);
                    painter.drawRect(QRectF(widgetPoint(guide.topLeft(), frame),
                                            widgetPoint(guide.bottomRight(), frame)).adjusted(1, 1, -1, -1));
                }
            };
            drawGuide(cameraFrame, Qt::SolidLine);
            drawGuide(cameraTracking, Qt::DashLine);
        }
        for (const auto& handle : handles) {
            const QPointF point = widgetPoint(handle.position, frame);
            if (handle.kind == 1) {
                painter.setPen(QPen(QColor(0, 0, 0, 90), 4));
                painter.setBrush(accent);
                painter.drawEllipse(point, 7, 7);
                painter.setPen(QPen(QColor(255, 255, 255, 230), 1.5));
                painter.setBrush(Qt::NoBrush);
                painter.drawEllipse(point, 7, 7);
            } else {
                painter.setPen(QPen(QColor(0, 0, 0, 90), 5));
                painter.setBrush(Qt::NoBrush);
                painter.drawEllipse(point, 11, 11);
                painter.setPen(QPen(QColor(255, 255, 255, 230), 2));
                painter.drawEllipse(point, 11, 11);
                painter.setPen(QPen(accent, 2));
                painter.drawLine(point + QPointF(-6, 0), point + QPointF(6, 0));
                painter.drawLine(point + QPointF(0, -6), point + QPointF(0, 6));
            }
        }
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && !handles.isEmpty()) {
            const QRectF frame = imageRect();
            if (!frame.isEmpty() && frame.contains(event->position())) {
                int chosen = 0;
                for (int index = handles.size() - 1; index >= 0; --index) {
                    const QPointF handlePoint = widgetPoint(handles[index].position, frame);
                    const double distance = std::hypot(event->position().x() - handlePoint.x(),
                                                       event->position().y() - handlePoint.y());
                    if (distance <= (handles[index].kind == 1 ? 14.0 : 16.0)) {
                        chosen = index;
                        break;
                    }
                }
                activeHandle = chosen;
                dragKind = handles[chosen].kind;
                if (onPressed) {
                    onPressed(dragKind, normalized(event->position(), frame));
                }
                event->accept();
                return;
            }
        }
        QLabel::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        const QRectF frame = imageRect();
        if (!frame.isEmpty() && (event->buttons() & Qt::LeftButton) && activeHandle >= 0) {
            if (onMoved) {
                onMoved(normalized(event->position(), frame));
            }
            event->accept();
            return;
        }
        if (!handles.isEmpty() && !frame.isEmpty()) {
            const QPointF point = event->position();
            if (frame.contains(point)) {
                bool radiusHandle = false;
                for (const auto& handle : handles) {
                    if (handle.kind != 1) {
                        continue;
                    }
                    const QPointF handlePoint = widgetPoint(handle.position, frame);
                    if (std::hypot(point.x() - handlePoint.x(), point.y() - handlePoint.y()) <= 14.0) {
                        radiusHandle = true;
                        break;
                    }
                }
                setCursor(radiusHandle ? Qt::SizeFDiagCursor : Qt::SizeAllCursor);
            } else {
                unsetCursor();
            }
        }
        QLabel::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && activeHandle >= 0) {
            activeHandle = -1;
            if (onReleased) {
                onReleased();
            }
            event->accept();
            return;
        }
        QLabel::mouseReleaseEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && !handles.isEmpty()
            && imageRect().contains(event->position())) {
            if (onDoubleClicked) {
                onDoubleClicked();
            }
            event->accept();
            return;
        }
        QLabel::mouseDoubleClickEvent(event);
    }

    void wheelEvent(QWheelEvent* event) override
    {
        if (!handles.isEmpty() && onWheel && event->angleDelta().y() != 0) {
            onWheel(event->angleDelta().y() > 0 ? 1 : -1);
            event->accept();
            return;
        }
        QLabel::wheelEvent(event);
    }

private:
    QRectF imageRect() const
    {
        const QPixmap current = pixmap();
        if (current.isNull() || width() <= 0 || height() <= 0) {
            return {};
        }
        const qreal ratio = current.devicePixelRatio() > 0 ? current.devicePixelRatio() : 1.0;
        const QSizeF logical(current.width() / ratio, current.height() / ratio);
        return QRectF(QPointF((width() - logical.width()) / 2.0,
                              (height() - logical.height()) / 2.0), logical);
    }

    static QPointF widgetPoint(const QPointF& normalized, const QRectF& frame)
    {
        return QPointF(frame.left() + normalized.x() * frame.width(),
                       frame.top() + normalized.y() * frame.height());
    }

    static QPointF normalized(const QPointF& point, const QRectF& frame)
    {
        return QPointF(std::clamp((point.x() - frame.left()) / frame.width(), 0.0, 1.0),
                       std::clamp((point.y() - frame.top()) / frame.height(), 0.0, 1.0));
    }

    QVector<PreviewHandle> handles;
    QRectF cameraFrame;
    QRectF cameraTracking;
    int activeHandle{-1};
    int dragKind{0};
};

class CurveView final : public QWidget {
public:
    explicit CurveView(QWidget* parent) : QWidget(parent)
    {
        setObjectName(QStringLiteral("editorAnimationCurve"));
        setAccessibleName(tr("关键帧数值曲线"));
        setMinimumHeight(112);
        setToolTip(tr("点击空白定位播放头；拖动菱形修改时间和值；选择自定义贝塞尔后拖动圆形手柄。"));
    }

    void setData(const editor::Channel& values, qint64 duration, qint64 position, double base,
                 const PropertyUi& property)
    {
        keys = values;
        length = duration;
        local = position;
        baseline = base;
        ui = property;
        update();
    }

    std::function<void(qint64)> scrub;
    std::function<void(qint64, const Keyframe&)> edit;

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        const auto colors = palette();
        const QColor accent = colors.color(QPalette::Highlight);
        const QRectF r = graph();
        if (r.isEmpty()) {
            return;
        }
        painter.fillRect(rect(), colors.color(QPalette::Base));
        painter.setPen(colors.color(QPalette::Mid));
        for (int i = 0; i <= 4; ++i) {
            const double x = r.left() + r.width() * i / 4;
            const double y = r.top() + r.height() * i / 4;
            painter.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()));
            painter.drawLine(QPointF(r.left(), y), QPointF(r.right(), y));
        }
        painter.setPen(colors.color(QPalette::Text));
        const auto axisValue = [this](double value) {
            return QString::number(value * ui.units, 'g', 4) + ui.suffix;
        };
        painter.drawText(QPointF(5, r.top() + 5), axisValue(ui.max));
        painter.drawText(QPointF(5, r.bottom()), axisValue(ui.min));
        if (length <= 0) {
            return;
        }
        painter.drawText(QRectF(r.left(), r.bottom() + 1, r.width(), 19), Qt::AlignLeft,
                         QStringLiteral("0.000 s"));
        painter.drawText(QRectF(r.left(), r.bottom() + 1, r.width(), 19), Qt::AlignRight,
                         QString::number(length / 1000.0, 'f', 3) + QStringLiteral(" s"));
        painter.setRenderHint(QPainter::Antialiasing);
        const auto at = [&](qint64 t) { return editor::valueAt(keys, t, baseline); };
        QPainterPath curve;
        curve.moveTo(point(0, at(0)));
        // Include exact key times so a Hold interval draws as a step even with a narrow graph.
        const int samples = std::clamp(int(r.width()), 2, 1200);
        auto key = editor::findKey(keys, 1);
        for (int i = 1; i <= samples; ++i) {
            const qint64 t = length * i / samples;
            while (key != keys.cend() && key->time <= t) {
                if (key != keys.cbegin() && (key - 1)->curve == Curve::Hold) {
                    curve.lineTo(point(key->time, (key - 1)->value));
                }
                curve.lineTo(point(key->time, key->value));
                ++key;
            }
            curve.lineTo(point(t, at(t)));
        }
        painter.setPen(QPen(accent, 2));
        painter.drawPath(curve);
        if (local >= 0 && local < length) {
            const double x = point(local, 0).x();
            painter.setPen(QPen(colors.color(QPalette::Text), 1, Qt::DashLine));
            painter.drawLine(QPointF(x, r.top()), QPointF(x, r.bottom()));
        }
        const auto i = keyIndex(local);
        if (const auto handles = bezierHandles(i)) {
            painter.setPen(QPen(colors.color(QPalette::Text), 1));
            painter.drawLine(point(keys[i].time, keys[i].value), handles->first);
            painter.drawLine(point(keys[i + 1].time, keys[i + 1].value), handles->second);
            painter.setBrush(colors.color(QPalette::Base));
            painter.drawEllipse(handles->first, 4, 4);
            painter.drawEllipse(handles->second, 4, 4);
        }
        for (const auto& marker : keys) {
            if (marker.time < 0 || marker.time >= length) {
                continue;
            }
            const auto p = point(marker.time, marker.value);
            painter.setPen(QPen(colors.color(QPalette::Text), 1));
            painter.setBrush(marker.time == local ? colors.color(QPalette::Text) : accent);
            painter.drawPolygon(QPolygonF{p + QPointF(0, -5), p + QPointF(5, 0),
                                           p + QPointF(0, 5), p + QPointF(-5, 0)});
        }
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton || length <= 0 || graph().isEmpty()) {
            return;
        }
        const auto p = event->position();
        const auto selected = keyIndex(local);
        if (const auto handles = bezierHandles(selected)) {
            if (near(p, handles->first) || near(p, handles->second)) {
                drag = near(p, handles->first) ? Drag::First : Drag::Second;
                draggedTime = local;
                return;
            }
        }
        for (const auto& key : keys) {
            if (key.time >= 0 && key.time < length && near(p, point(key.time, key.value))) {
                drag = Drag::Key;
                draggedTime = key.time;
                grabOffset = p - point(key.time, key.value);
                if (scrub) {
                    scrub(draggedTime);
                }
                return;
            }
        }
        drag = Drag::Playhead;
        if (scrub) {
            scrub(timeAt(p));
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (!(event->buttons() & Qt::LeftButton) || drag == Drag::None || length <= 0) {
            return;
        }
        const QPointF p = event->position();
        if (drag == Drag::Playhead) {
            if (scrub) {
                scrub(timeAt(p));
            }
            return;
        }
        const auto i = keyIndex(draggedTime);
        if (i < 0 || !edit) {
            return;
        }
        auto key = keys[i];
        if (drag == Drag::Key) {
            const auto adjusted = p - grabOffset;
            const qint64 earliest = i > 0 ? std::max<qint64>(0, keys[i - 1].time + 1) : 0;
            const qint64 latest = i + 1 < keys.size()
                ? std::min(length - 1, keys[i + 1].time - 1) : length - 1;
            key.time = std::clamp(timeAt(adjusted), earliest, latest);
            key.value = valueAt(adjusted);
        } else if (i + 1 < keys.size()) {
            const auto& end = keys[i + 1];
            const auto from = point(key.time, key.value);
            const auto to = point(end.time, end.value);
            const double x = (p.x() - from.x()) / (to.x() - from.x());
            const double y = qFuzzyCompare(to.y(), from.y()) ? 0.5
                : std::clamp((p.y() - from.y()) / (to.y() - from.y()), 0.0, 1.0);
            if (drag == Drag::First) {
                key.first = {std::clamp(x, 0.0, key.second.x()), y};
            } else {
                key.second = {std::clamp(x, key.first.x(), 1.0), y};
            }
        }
        const auto old = std::exchange(draggedTime, key.time);
        edit(old, key);
    }

    void mouseReleaseEvent(QMouseEvent*) override { drag = Drag::None; }

private:
    enum class Drag { None, Playhead, Key, First, Second };
    Drag drag{Drag::None};
    qint64 draggedTime{0};
    QPointF grabOffset;
    editor::Channel keys;
    qint64 length{0};
    qint64 local{-1};
    double baseline{0};
    PropertyUi ui{{}, 0, 1, 1, {}};

    QRectF graph() const { return QRectF(rect()).adjusted(64, 11, -13, -22); }
    QPointF point(qint64 t, double value) const
    {
        const auto r = graph();
        return {r.left() + r.width() * t / std::max<qint64>(1, length),
                r.bottom() - r.height() * (value - ui.min) / (ui.max - ui.min)};
    }
    qint64 timeAt(const QPointF& p) const
    {
        const auto r = graph();
        return std::clamp(qRound64((p.x() - r.left()) * length / r.width()), qint64(0), length - 1);
    }
    double valueAt(const QPointF& p) const
    {
        const auto r = graph();
        return ui.min + (ui.max - ui.min) * std::clamp((r.bottom() - p.y()) / r.height(), 0.0, 1.0);
    }
    qsizetype keyIndex(qint64 t) const
    {
        const auto key = editor::findKey(keys, t);
        return key != keys.cend() && key->time == t ? key - keys.cbegin() : -1;
    }
    std::optional<std::pair<QPointF, QPointF>> bezierHandles(qsizetype i) const
    {
        if (i < 0 || i + 1 >= keys.size() || keys[i].curve != Curve::Bezier
            || keys[i].time < 0 || keys[i + 1].time >= length) {
            return std::nullopt;
        }
        const auto from = point(keys[i].time, keys[i].value);
        const auto delta = point(keys[i + 1].time, keys[i + 1].value) - from;
        const auto control = [&](const QPointF& p) {
            return from + QPointF(delta.x() * p.x(), delta.y() * p.y());
        };
        return std::pair{control(keys[i].first), control(keys[i].second)};
    }
    static bool near(const QPointF& a, const QPointF& b)
    {
        return std::hypot(a.x() - b.x(), a.y() - b.y()) <= 8;
    }
};


} // namespace

namespace {

void setEditorButtonIcon(QPushButton* button, const QIcon& glyph, const QString& label)
{
    button->setIcon(glyph);
    button->setToolTip(label);
    button->setAccessibleName(label);
}

QPushButton* editorIconButton(QWidget* parent, const QIcon& glyph, const QString& label)
{
    auto* button = new HydrocapIconButton(parent);
    setEditorButtonIcon(button, glyph, label);
    return button;
}

constexpr qint64 previewSeekStep = 5000;

} // namespace

struct HydrocapEditorWindow::Workspace {
    explicit Workspace(HydrocapEditorWindow& window);
    ~Workspace();
    void open(const QString& path, const QString& directory);
    void releaseMedia();
    void addLibraryPath(const QString& path);
    void queueAssetInfo(const QString& path);
    void loadNextAsset();
    void finishAssetInfo();
    void refreshAssetItem(const QString& path, const Asset& asset, const QImage& thumbnail);
    void removeAssetFromLibrary(const QString& path);
    void applyAssetFilter();
    void appendAsset(const QString& path, qint64 position, int track,
                     std::optional<std::pair<qint64, qint64>> retained = std::nullopt);
    qint64 assetLength(const QString& path);
    void seek(qint64 position);
    void loadPreviewFrame(const Project& source, qint64 position);
    Hit previewHit(const Project& source, qint64 position) const;
    const Project& previewProject() const;
    qint64 previewPosition() const;
    void beginSettingsPreview();
    void placeSettingsWindow(QDialog& dialog);
    void showSettingsPreview(Project draft, qint64 position);
    void endSettingsPreview();
    void stop();
    void startPrime(qint64 target);
    void stopPrime(bool restorePosition);
    void update();
    void updatePlayhead();
    void relayout();
    void fitTimelineZoom(const QString& source);
    void consumePreviewFrame();
    void refreshPreview();
    void updatePreviewHandles();
    QRectF previewSourceRect() const;
    void updateAnimationPanel();
    void updateEffectInspector(const Effect* effect);
    struct SettingsView;
    void refreshPropertyRows(SettingsView& view, bool floating);
    std::optional<Effect> effectForPropertyEdit(SettingsTarget target) const;
    void applyAnimatedSettings(Effect& effect, SettingsTarget target) const;
    bool putAnimatedProperty(Effect effect, Property group, bool floating);
    void editNativeProperty(SettingsTarget target, bool floating, Property property,
                            std::optional<double> value);
    void updateKeyframeLanes();
    bool moveLaneKey(int row, qint64 from, qint64 to);
    void removeLaneKey(int row, qint64 at);
    void showAnimationPanel();
    void jumpAnimationKey(bool next);
    void toggleAnimationKey();
    int activeSelectedEffect() const;
    void beginPreviewEdit(int kind, const QPointF& point);
    void movePreviewEdit(const QPointF& point);
    void endPreviewEdit();
    void adjustPreview(int steps);
    void recoverPreview(const QString& message);
    void finishProxy(bool success, const QString& detail);
    void cancelProxy();
    bool insertEffect(EffectKind kind, qint64 position, int track);
    bool insertDroppedEffects(const QVector<Effect>& planned);
    void configureDroppedItem(const Timeline::DropRequest& request);
    void editClip(int index);
    SettingsPane makeEffectSettings(int index, QWidget* parent);
    SettingsPane makeClipSettings(int index, QWidget* parent);
    SettingsTarget settingsTarget(bool video, int index) const;
    int settingsIndex(SettingsTarget target) const;
    void updateSettingsSidebar();
    void openSettings(SettingsTarget target);
    void attachSettingsPane(SettingsTarget target, bool floating);
    void settingsFieldChanged(bool floating, QWidget* pane, QWidget* field);
    void updateSettingsTrial(QWidget* field = nullptr);
    std::optional<SettingsValue> checkedSettings(SettingsView& view);
    bool saveSettings(bool floating);
    void resetSettings(bool floating);
    bool confirmUnsavedSettings();
    bool closeSettings();
    void fitEffectsToDuration();
    void editProperties(int index);
    void editAutoZoomDefaults();
    void split();
    void cutAt(qint64 at, int row);
    void merge();
    void remove();
    void exportVideo();
    QPair<qint64, qint64> selection() const;
    QSize canvasSize() const;

    HydrocapEditorWindow& window;
    Project project;
    QString original;
    QHash<QString, Project> drafts;
    QString exportPath;
    QHash<QString, Asset> assetCache;
    QSet<QString> zoomFitted;
    Library* assets;
    QLineEdit* mediaSearch{nullptr};
    QComboBox* mediaFilter{nullptr};
    QFutureWatcher<AssetLoadResult>* assetWatcher{nullptr};
    bool mediaSuspended{true};
    bool assetLoading{false};
    QQueue<QString> assetQueue;
    QSet<QString> assetQueued;
    QSet<QString> assetLoaded;
    QSet<QString> assetFailed;
    Timeline* timeline;
    PreviewView* preview;
    QWidget* effectInspector;
    QLabel* inspectorTitle;
    QLabel* inspectorHint;
    QVBoxLayout* sidebarSettingsLayout{};
    ModelessSettingsDialog* settingsWindow{};
    QVBoxLayout* popupSettingsLayout{};
    struct SettingsView {
        SettingsTarget target;
        SettingsPane pane;
        QVariantList original;
        qint64 start{};
        qint64 length{};
        int track{};
        QList<Effect> effectsVersion;
        QList<Clip> clipsVersion;
    };
    std::optional<SettingsView> sidebarSettings;
    std::optional<SettingsView> popupSettings;
    std::optional<bool> settingsOwner; // true: floating pane; false: sidebar pane.
    std::optional<AnimatedSettingsDraft> animatedSettings;
    bool updatingSettings{false};
    QPushButton* keyframeLaneToggle{};
    editor::KeyframeLane* keyframeLane{};
    QVector<Property> laneGroups;
    int laneEffect{-1};
    QPushButton* animationToggle;
    QWidget* animationPanel;
    QLabel* animationTitle;
    QComboBox* animationProperty;
    QComboBox* animationCurve;
    QDoubleSpinBox* animationValue;
    QPushButton* previousKey;
    QPushButton* nextKey;
    QPushButton* addKey;
    CurveView* curveView;
    int animationKind{-1};
    int previewDragEffect{-1};
    int previewDragKind{0};
    QPointF previewPressPoint;
    QPointF previewDragOffset;
    double previewDragRadius{0};
    double previewDragDistance{0};
    double previewDragWeight{1};
    double previewDragScale{1};
    QLabel* status;
    QLabel* time;
    QPushButton* play;
    QPushButton* exportButton;
    QMediaPlayer* player;
    QVideoSink* sink;
    QAudioOutput* audioOutput;
    struct AsyncFrameSlot {
        std::mutex mutex;
        std::condition_variable cv;
        std::condition_variable drainedCv;
        QVideoFrame pendingFrame;
        std::uint64_t pendingRevision{0};
        bool hasPending{false};
        bool converting{false};
        bool accepting{true};
        QImage readyImage;
        std::uint64_t readyRevision{0};
        bool stopping{false};
        std::thread worker;

        AsyncFrameSlot()
        {
            worker = std::thread([this] {
                while (true) {
                    QVideoFrame local;
                    std::uint64_t rev = 0;
                    {
                        std::unique_lock lock(mutex);
                        cv.wait(lock, [this] { return stopping || hasPending; });
                        if (stopping) {
                            pendingFrame = QVideoFrame{};
                            return;
                        }
                        local = std::move(pendingFrame);
                        pendingFrame = QVideoFrame{};
                        rev = pendingRevision;
                        hasPending = false;
                        converting = true;
                    }
                    // 在后台线程执行 QVideoFrame::toImage() 并立刻释放底层硬件解码表面，
                    // 避免 GUI 线程同步回读卡顿或耗尽 D3D11 解码表面池。
                    QImage converted = local.isValid() ? local.toImage() : QImage();
                    local = QVideoFrame{};
                    {
                        std::lock_guard lock(mutex);
                        converting = false;
                        if (!stopping && accepting && !converted.isNull() && rev > readyRevision) {
                            readyImage = std::move(converted);
                            readyRevision = rev;
                        }
                    }
                    drainedCv.notify_all();
                }
            });
        }

        ~AsyncFrameSlot() { stop(); }

        void submit(const QVideoFrame& frame, std::uint64_t rev)
        {
            {
                std::lock_guard lock(mutex);
                if (stopping || !accepting) {
                    return;
                }
                pendingFrame = frame;
                pendingRevision = rev;
                hasPending = true;
            }
            cv.notify_one();
        }

        bool takeLatest(std::uint64_t afterRevision, QImage& outImage, std::uint64_t& outRevision)
        {
            std::lock_guard lock(mutex);
            if (readyRevision > afterRevision && !readyImage.isNull()) {
                outImage = std::move(readyImage);
                outRevision = readyRevision;
                return true;
            }
            return false;
        }

        void clear(std::uint64_t floorRevision, bool pauseAccepting = false)
        {
            std::unique_lock lock(mutex);
            if (pauseAccepting) {
                accepting = false;
            }
            pendingFrame = QVideoFrame{};
            hasPending = false;
            readyImage = QImage();
            if (readyRevision < floorRevision) {
                readyRevision = floorRevision;
            }
            drainedCv.wait(lock, [this] { return !converting; });
            readyImage = QImage();
            if (readyRevision < floorRevision) {
                readyRevision = floorRevision;
            }
        }

        void resume()
        {
            std::lock_guard lock(mutex);
            accepting = true;
        }

        void stop()
        {
            {
                std::lock_guard lock(mutex);
                if (stopping) {
                    return;
                }
                stopping = true;
                pendingFrame = QVideoFrame{};
                hasPending = false;
                readyImage = QImage();
            }
            cv.notify_all();
            if (worker.joinable()) {
                worker.join();
            }
        }
    };
    // A notification contains no decoder frame and can be updated from the renderer thread.
    std::shared_ptr<std::atomic_uint64_t> frameRevision{std::make_shared<std::atomic_uint64_t>(0)};
    std::shared_ptr<AsyncFrameSlot> frameConverter{std::make_shared<AsyncFrameSlot>()};
    std::uint64_t displayedRevision{0};
    QSize previewSize;
    qint64 renderedPosition{-1};
    QFutureWatcher<bool>* proxyWatcher{nullptr};
    std::shared_ptr<std::atomic_bool> proxyCancel;
    std::shared_ptr<std::string> proxyError;
    int proxyGeneration{0};
    QTemporaryDir proxyDirectory;
    QHash<QString, QString> proxyPaths;
    QSet<QString> failedPreviews;
    QString proxySource;
    QString proxyOutput;
    int proxySerial{0};
    QTimer* timer;
    QTimer* previewTimer;
    QTimer* exportTimer;
    QFutureWatcher<QString>* exportWatcher;
    QElapsedTimer clock;
    qint64 playBase{0};
    qint64 lastPlayerPosition{-1};
    bool playheadAnchored{true};
    qint64 pendingSeek{-1};
    qint64 paintedPosition{-1};
    bool priming{false};
    qint64 primeTarget{-1};
    int primeGeneration{0};
    Hit current;
    QImage lastFrame;
    struct SettingsPreview {
        std::optional<Project> draft;
        qint64 position;
        Hit originalHit;
        qint64 originalPosition;
        QImage originalFrame;
        QString originalStatus;
    };
    std::optional<SettingsPreview> settingsPreview;
    std::atomic_bool cancelled{false};
    std::atomic_int exportProgress{0};
    HydrocapEditorHistory history;
    bool suppressHistory{false};
    QString projectFilePath;
    QPushButton* undoButton{nullptr};
    QPushButton* redoButton{nullptr};
    QPushButton* saveProjectButton{nullptr};
    QPushButton* openProjectButton{nullptr};
    QPushButton* subtitleButton{nullptr};

    void recordUndoPoint();
    void updateHistoryButtons();
    bool undoEdit();
    bool redoEdit();
    void saveProjectInteractive();
    void openProjectInteractive();
    bool saveProjectFile(const QString& filePath, QString* error = nullptr);
    bool loadProjectFile(const QString& filePath, QString* error = nullptr);
    void openSubtitleDialog();
    [[nodiscard]] int sourceNativeFps() const;
};

HydrocapEditorWindow::Workspace::Workspace(HydrocapEditorWindow& owner) : window(owner)
{
    window.setWindowTitle(tr("录制剪辑"));
    window.setWindowIcon(icon(HydrocapIcon::Scissors));
    window.resize(1320, 850);
    window.setMinimumSize(520, 480);
    auto* root = new QVBoxLayout(&window);
    // Let the window shrink before the resize handler recalculates the timeline height.
    root->setSizeConstraint(QLayout::SetNoConstraint);
    auto* workspace = new QSplitter(Qt::Vertical, &window);
    workspace->setChildrenCollapsible(false);
    root->addWidget(workspace, 1);
    auto* upper = new QMainWindow(workspace);
    // QMainWindow defaults to a top-level window; only the upper pane hosts docks.
    upper->setWindowFlags(Qt::Widget);
    upper->setObjectName(QStringLiteral("editorDockWorkspace"));
    upper->setDockOptions(QMainWindow::AllowTabbedDocks | QMainWindow::ForceTabbedDocks);
    upper->setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::North);
    const auto createDock = [upper](const QString& title, const QString& name) {
        auto* dock = new QDockWidget(title, upper);
        dock->setObjectName(name);
        // No closing or floating: every pane remains reachable in the workspace.
        dock->setFeatures(QDockWidget::DockWidgetMovable);
        return dock;
    };
    auto* mediaDock = createDock(tr("素材库"), QStringLiteral("editorMediaDock"));
    auto* effectsDock = createDock(tr("效果库"), QStringLiteral("editorEffectsDock"));
    auto* propertiesDock = createDock(tr("属性"), QStringLiteral("editorPropertiesDock"));

    auto* assetPage = new QWidget(mediaDock);
    assetPage->setMinimumWidth(220);
    auto* assetLayout = new QVBoxLayout(assetPage);
    auto* import = new HydrocapFlatButton(tr("导入素材…"), assetPage);
    import->setIcon(icon(HydrocapIcon::FolderOpen));
    import->setIconSize(QSize(18, 18));
    import->setToolTip(tr("导入本地视频或图片素材"));
    import->setAccessibleName(tr("导入素材…"));
    auto* filterRow = new QHBoxLayout;
    mediaSearch = new QLineEdit(assetPage);
    mediaSearch->setObjectName(QStringLiteral("editorMediaSearch"));
    mediaSearch->setPlaceholderText(tr("搜索素材名称…"));
    mediaSearch->setClearButtonEnabled(true);
    mediaFilter = new HydrocapComboBox(assetPage);
    mediaFilter->setObjectName(QStringLiteral("editorMediaFilter"));
    mediaFilter->addItems({tr("全部素材"), tr("视频"), tr("图片")});
    filterRow->addWidget(mediaSearch, 1);
    filterRow->addWidget(mediaFilter);
    assets = new Library(assetMime, assetPage);
    assets->setObjectName(QStringLiteral("editorMediaLibrary"));
    assets->setItemDelegate(new AssetDelegate(assets));
    assets->setMouseTracking(true);
    assets->setContextMenuPolicy(Qt::CustomContextMenu);
    assets->setSpacing(0);
    assetLayout->addWidget(import, 0, Qt::AlignLeft);
    assetLayout->addLayout(filterRow);
    assetLayout->addWidget(assets, 1);
    mediaDock->setWidget(assetPage);
    auto* effects = new Library(effectMime, effectsDock);
    effects->setMinimumWidth(220);
    effects->setObjectName(QStringLiteral("editorEffectLibrary"));
    effects->setItemDelegate(new EffectDelegate(effects));
    effects->setMouseTracking(true);
    effects->setContextMenuPolicy(Qt::CustomContextMenu);
    effects->setSpacing(0);
    for (auto kind : effectKinds) {
        auto* item = new QListWidgetItem(effectName(kind), effects);
        item->setData(Qt::UserRole, int(kind));
        item->setData(effectDescriptionRole, effectDescription(kind));
        item->setToolTip(effectDescription(kind) + QStringLiteral("\n")
                         + tr("左键拖放或双击添加；右键拖放可先设置参数")
                         + (kind == EffectKind::Zoom ? QStringLiteral("\n") + tr("右键可设置自动生成规则")
                                                      : QString()));
        item->setSizeHint(QSize(0, 72));
    }
    effectsDock->setWidget(effects);
    QObject::connect(effects, &QListWidget::customContextMenuRequested, &window,
                     [this, effects](const QPoint& pos) {
        const auto* item = effects->itemAt(pos);
        if (!item || item->data(Qt::UserRole).toInt() != int(EffectKind::Zoom)) {
            return;
        }
        QMenu menu(effects);
        menu.addAction(tr("自动放大生成设置…"), &window, [this] { editAutoZoomDefaults(); });
        menu.exec(effects->viewport()->mapToGlobal(pos));
    });
    effectInspector = new QWidget(propertiesDock);
    effectInspector->setObjectName(QStringLiteral("editorEffectInspector"));
    effectInspector->setMinimumWidth(230);
    effectInspector->setMaximumWidth(440);
    auto* inspectorLayout = new QVBoxLayout(effectInspector);
    inspectorLayout->setContentsMargins(6, 4, 6, 4);
    inspectorLayout->setSpacing(3);
    inspectorTitle = new QLabel(tr("效果属性"), effectInspector);
    auto font = inspectorTitle->font();
    font.setBold(true);
    inspectorTitle->setFont(font);
    inspectorLayout->addWidget(inspectorTitle);
    inspectorHint = new QLabel(tr("选中时间线上的效果即可调整属性"), effectInspector);
    inspectorHint->setWordWrap(true);
    inspectorLayout->addWidget(inspectorHint);
    sidebarSettingsLayout = new QVBoxLayout;
    sidebarSettingsLayout->setContentsMargins(0, 0, 0, 0);
    inspectorLayout->addLayout(sidebarSettingsLayout, 1);
    propertiesDock->setWidget(effectInspector);

    auto* previewHost = new QWidget(upper);
    auto* previewLayout = new QVBoxLayout(previewHost);
    preview = new PreviewView(previewHost);
    preview->setObjectName(QStringLiteral("editorPreview"));
    preview->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    preview->setMinimumHeight(170);
    previewLayout->addWidget(preview, 1);
    auto* transport = new QHBoxLayout;
    auto* backward = editorIconButton(previewHost, icon(HydrocapIcon::Rewind),
                                      tr("后退 5 秒"));
    backward->setObjectName(QStringLiteral("editorSeekBackward"));
    play = editorIconButton(previewHost, icon(HydrocapIcon::Play), tr("播放"));
    play->setObjectName(QStringLiteral("editorPlay"));
    auto* forward = editorIconButton(previewHost, icon(HydrocapIcon::FastForward),
                                     tr("前进 5 秒"));
    forward->setObjectName(QStringLiteral("editorSeekForward"));
    time = new QLabel(previewHost);
    time->setObjectName(QStringLiteral("editorTime"));
    transport->addStretch();
    auto* playbackControls = new HydrocapSegmentedButtons(previewHost, {backward, play, forward});
    playbackControls->setObjectName(QStringLiteral("editorPlaybackControls"));
    transport->addWidget(playbackControls);
    transport->addWidget(time);
    animationToggle = new HydrocapFlatButton(tr("曲线编辑器"), previewHost);
    animationToggle->setObjectName(QStringLiteral("editorToggleAnimation"));
    animationToggle->setCheckable(true);
    animationToggle->setEnabled(false);
    animationToggle->setToolTip(tr("打开高级曲线编辑器；基本关键帧可直接在效果属性中设置"));
    transport->addWidget(animationToggle);
    transport->addStretch();
    previewLayout->addLayout(transport);
    animationPanel = new QWidget(previewHost);
    animationPanel->setObjectName(QStringLiteral("editorAnimationPanel"));
    auto* animationLayout = new QVBoxLayout(animationPanel);
    animationLayout->setContentsMargins(0, 2, 0, 0);
    auto* propertyRow = new QHBoxLayout;
    animationTitle = new QLabel(animationPanel);
    animationProperty = new HydrocapComboBox(animationPanel);
    animationProperty->setObjectName(QStringLiteral("editorAnimationProperty"));
    animationProperty->setAccessibleName(tr("动画属性"));
    animationValue = new QDoubleSpinBox(animationPanel);
    animationValue->setObjectName(QStringLiteral("editorAnimationValue"));
    animationValue->setAccessibleName(tr("当前帧的属性值"));
    animationValue->setDecimals(2);
    animationValue->setKeyboardTracking(false);
    propertyRow->addWidget(animationTitle, 1);
    propertyRow->addWidget(animationProperty);
    propertyRow->addWidget(animationValue);
    animationLayout->addLayout(propertyRow);
    auto* keyRow = new QHBoxLayout;
    previousKey = new HydrocapFlatButton(tr("上一关键帧"), animationPanel);
    previousKey->setObjectName(QStringLiteral("editorPreviousKey"));
    previousKey->setToolTip(tr("跳到上一个关键帧"));
    nextKey = new HydrocapFlatButton(tr("下一关键帧"), animationPanel);
    nextKey->setObjectName(QStringLiteral("editorNextKey"));
    nextKey->setToolTip(tr("跳到下一个关键帧"));
    addKey = new HydrocapFlatButton(tr("◇ 设关键帧"), animationPanel);
    addKey->setObjectName(QStringLiteral("editorAddKey"));
    animationCurve = new HydrocapComboBox(animationPanel);
    animationCurve->setObjectName(QStringLiteral("editorKeyframeInterpolation"));
    animationCurve->setAccessibleName(tr("到下一关键帧的插值"));
    animationCurve->setToolTip(tr("当前关键帧到下一关键帧的曲线"));
    animationCurve->addItems({tr("线性"), tr("缓入缓出"), tr("先慢后快"), tr("先快后慢"),
                              tr("保持"), tr("自定义贝塞尔")});
    keyRow->addWidget(previousKey);
    keyRow->addWidget(addKey);
    keyRow->addWidget(nextKey);
    keyRow->addStretch();
    keyRow->addWidget(animationCurve);
    animationLayout->addLayout(keyRow);
    curveView = new CurveView(animationPanel);
    animationLayout->addWidget(curveView);
    animationPanel->hide();
    previewLayout->addWidget(animationPanel);
    upper->setCentralWidget(previewHost);
    upper->addDockWidget(Qt::LeftDockWidgetArea, mediaDock);
    upper->addDockWidget(Qt::LeftDockWidgetArea, effectsDock);
    upper->addDockWidget(Qt::RightDockWidgetArea, propertiesDock);
    upper->tabifyDockWidget(mediaDock, effectsDock);
    mediaDock->raise();
    upper->resizeDocks({mediaDock, propertiesDock}, {260, 270}, Qt::Horizontal);
    workspace->addWidget(upper);

    auto* lower = new QWidget(workspace);
    lower->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    auto* lowerLayout = new QVBoxLayout(lower);
    auto* tools = new QHBoxLayout;
    lowerLayout->addLayout(tools);
    auto* selectTool = editorIconButton(lower, icon(HydrocapIcon::Cursor), tr("选择"));
    selectTool->setObjectName(QStringLiteral("editorSelectTool"));
    selectTool->setCheckable(true);
    selectTool->setChecked(true);
    selectTool->setToolTip(tr("选择素材或效果，拖动移动，拖动两端裁剪"));
    auto* scissorsTool = editorIconButton(lower, icon(HydrocapIcon::Scissors), tr("剪刀"));
    scissorsTool->setObjectName(QStringLiteral("editorScissorsTool"));
    scissorsTool->setCheckable(true);
    scissorsTool->setToolTip(tr("移动鼠标预览切割线，点击素材或效果即可剪开"));
    auto* toolGroup = new HydrocapSegmentedButtons(
        lower, {selectTool, scissorsTool}, HydrocapSegmentedButtons::Mode::Exclusive);
    toolGroup->setObjectName(QStringLiteral("editorToolGroup"));
    tools->addWidget(toolGroup);
    tools->addSpacing(10);
    undoButton = editorIconButton(lower, icon(HydrocapIcon::Undo), tr("撤销（Ctrl+Z）"));
    undoButton->setObjectName(QStringLiteral("editorUndo"));
    undoButton->setEnabled(false);
    redoButton = new HydrocapFlatButton(tr("重做"), lower);
    redoButton->setObjectName(QStringLiteral("editorRedo"));
    redoButton->setToolTip(tr("重做（Ctrl+Y）"));
    redoButton->setEnabled(false);
    tools->addWidget(undoButton);
    tools->addWidget(redoButton);
    tools->addSpacing(10);
    auto* addVideoTrackButton = editorIconButton(lower, icon(HydrocapIcon::VideoTrackPlus), tr("添加视频轨道"));
    addVideoTrackButton->setObjectName(QStringLiteral("editorAddVideoTrack"));
    auto* addTrackButton = editorIconButton(lower, icon(HydrocapIcon::ListPlus), tr("添加效果轨道"));
    addTrackButton->setObjectName(QStringLiteral("editorAddTrack"));
    tools->addWidget(addVideoTrackButton);
    tools->addWidget(addTrackButton);
    tools->addSpacing(10);
    auto* cut = editorIconButton(lower, icon(HydrocapIcon::ScissorsDashed), tr("在播放头剪开"));
    cut->setObjectName(QStringLiteral("editorSplit"));
    auto* join = editorIconButton(lower, icon(HydrocapIcon::Merge), tr("合并相邻素材"));
    join->setObjectName(QStringLiteral("editorMerge"));
    auto* erase = editorIconButton(lower, icon(HydrocapIcon::Trash), tr("删除选中"));
    erase->setObjectName(QStringLiteral("editorDeleteSelection"));
    tools->addWidget(cut);
    tools->addWidget(join);
    tools->addWidget(erase);
    tools->addSpacing(10);
    auto* markIn = editorIconButton(lower, icon(HydrocapIcon::RangeStart), tr("设区间起点"));
    markIn->setObjectName(QStringLiteral("editorMarkIn"));
    auto* markOut = editorIconButton(lower, icon(HydrocapIcon::RangeEnd), tr("设区间终点"));
    markOut->setObjectName(QStringLiteral("editorMarkOut"));
    tools->addWidget(markIn);
    tools->addWidget(markOut);
    keyframeLaneToggle = new HydrocapFlatButton(tr("关键帧行"), lower);
    keyframeLaneToggle->setObjectName(QStringLiteral("editorToggleKeyframeLanes"));
    keyframeLaneToggle->setCheckable(true);
    keyframeLaneToggle->setEnabled(false);
    keyframeLaneToggle->setToolTip(tr("展开所选效果的关键帧，直接在时间线移动、跳转和删除"));
    tools->addWidget(keyframeLaneToggle);
    saveProjectButton = new HydrocapFlatButton(tr("保存工程"), lower);
    saveProjectButton->setObjectName(QStringLiteral("editorSaveProject"));
    saveProjectButton->setToolTip(tr("保存为 .hcap.json 工程文件（Ctrl+S）"));
    openProjectButton = new HydrocapFlatButton(tr("打开工程"), lower);
    openProjectButton->setObjectName(QStringLiteral("editorOpenProject"));
    openProjectButton->setToolTip(tr("打开 .hcap.json 工程文件（Ctrl+O）"));
    tools->addWidget(saveProjectButton);
    tools->addWidget(openProjectButton);
    auto* zoom = new QSlider(Qt::Horizontal, lower);
    zoom->setObjectName(QStringLiteral("editorTimelineZoom"));
    zoom->setRange(12, 600);
    zoom->setValue(86);
    zoom->setMaximumWidth(140);
    zoom->setAccessibleName(tr("时间线缩放"));
    tools->addStretch();
    tools->addWidget(new QLabel(tr("时间线缩放"), lower));
    tools->addWidget(zoom);
    auto* scroll = new QScrollArea(lower);
    scroll->setWidgetResizable(true);
    scroll->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    timeline = new Timeline(project, scroll);
    timeline->setObjectName(QStringLiteral("editorTimeline"));
    timeline->scroll = scroll;
    timeline->zoomSlider = zoom;
    scroll->setObjectName(QStringLiteral("editorTimelineScroll"));
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    scroll->setWidget(timeline);
    QObject::connect(scroll->horizontalScrollBar(), &QScrollBar::valueChanged,
                     timeline, [this](int value) {
        const QRect viewport = timeline->scroll ? timeline->scroll->viewport()->geometry()
                                                : timeline->rect();
        const int left = std::min(timeline->lastScroll, value);
        const int right = std::max(timeline->lastScroll, value) + viewport.width();
        timeline->lastScroll = value;
        timeline->update(QRect(left, 0, right - left, timeline->height()));
        updateKeyframeLanes();
    });
    lowerLayout->addWidget(scroll, 1);
    keyframeLane = new editor::KeyframeLane(lower);
    keyframeLane->hide();
    lowerLayout->addWidget(keyframeLane);
    workspace->addWidget(lower);
    workspace->setStretchFactor(0, 1);
    workspace->setStretchFactor(1, 0);
    workspace->setSizes({600, 190});

    auto* footer = new QHBoxLayout;
    status = new QLabel(&window);
    status->setObjectName(QStringLiteral("editorStatus"));
    status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    subtitleButton = new HydrocapFlatButton(tr("字幕与配音…"), &window);
    subtitleButton->setObjectName(QStringLiteral("editorSubtitles"));
    subtitleButton->setToolTip(tr("打开字幕编辑、语音识别与配音合成对话框"));
    exportButton = new HydrocapFlatButton(tr("导出…"), &window);
    exportButton->setProperty("hydrocapPrimary", true);
    exportButton->setIcon(icon(HydrocapIcon::Download));
    exportButton->setIconSize(QSize(18, 18));
    setEditorButtonIcon(exportButton, icon(HydrocapIcon::Download), tr("导出…"));
    exportButton->setObjectName(QStringLiteral("editorExport"));
    footer->addWidget(status, 1);
    footer->addWidget(subtitleButton);
    footer->addWidget(exportButton);
    root->addLayout(footer);

    player = new QMediaPlayer(&window);
    sink = new QVideoSink(&window);
    player->setVideoSink(sink);
    proxyCancel = std::make_shared<std::atomic_bool>(false);
    proxyError = std::make_shared<std::string>();
    proxyWatcher = new QFutureWatcher<bool>(&window);
    QObject::connect(proxyWatcher, &QFutureWatcher<bool>::finished, &window, [this] {
        if (proxyWatcher->property("proxyGeneration").toInt() != proxyGeneration) {
            return;
        }
        const bool success = proxyWatcher->result();
        const QString detail = proxyError ? QString::fromStdString(*proxyError).trimmed().right(600)
                                          : QString();
        qInfo().noquote() << "[editor] 兼容预览转码结束 success=" << success;
        finishProxy(success, detail);
    });
    audioOutput = new QAudioOutput(&window);
    player->setAudioOutput(audioOutput);
    timer = new QTimer(&window);
    timer->setInterval(25);
    previewTimer = new QTimer(&window);
    previewTimer->setInterval(33);
    QObject::connect(previewTimer, &QTimer::timeout, &window, [this] { consumePreviewFrame(); });
    assetWatcher = new QFutureWatcher<AssetLoadResult>(&window);
    QObject::connect(assetWatcher, &QFutureWatcher<AssetLoadResult>::finished, &window,
                     [this] { finishAssetInfo(); });
    exportWatcher = new QFutureWatcher<QString>(&window);
    exportTimer = new QTimer(&window);
    exportTimer->setInterval(250);
    const auto button = [this](QPushButton* control, auto action) {
        QObject::connect(control, &QPushButton::clicked, &window, action);
    };
    QObject::connect(keyframeLaneToggle, &QPushButton::toggled, &window, [this] { updateKeyframeLanes(); });
    keyframeLane->seek = [this](qint64 at) { stop(); seek(at); };
    keyframeLane->moveKey = [this](int row, qint64 from, qint64 to) { return moveLaneKey(row, from, to); };
    keyframeLane->removeKey = [this](int row, qint64 at) { removeLaneKey(row, at); };
    QObject::connect(animationToggle, &QPushButton::toggled, &window, [this](bool shown) {
        animationPanel->setVisible(shown);
        updateAnimationPanel();
    });
    QObject::connect(animationProperty, &QComboBox::currentIndexChanged, &window,
                     [this](int) { updateAnimationPanel(); });
    QObject::connect(animationValue, &QDoubleSpinBox::valueChanged, &window, [this](double value) {
        const int index = activeSelectedEffect();
        if (index < 0 || animationProperty->currentIndex() < 0 || timer->isActive()) {
            return;
        }
        auto& effect = project.effects[index];
        const auto property = static_cast<Property>(animationProperty->currentData().toInt());
        setPropertyAt(effect, property, timeline->position, value / propertyUi(effect.kind, property).units);
        update();
    });
    QObject::connect(animationCurve, &QComboBox::activated, &window, [this](int mode) {
        const int index = activeSelectedEffect();
        if (index < 0 || animationProperty->currentIndex() < 0 || timer->isActive()) {
            return;
        }
        auto& effect = project.effects[index];
        auto& keys = effect.channels[animationProperty->currentData().toInt()];
        const auto key = editor::findKey(keys, timeline->position - effect.start);
        if (key != keys.cend() && key->time == timeline->position - effect.start) {
            const auto slot = key - keys.cbegin();
            keys[slot].curve = static_cast<Curve>(mode);
            update();
        }
    });
    button(previousKey, [this] { jumpAnimationKey(false); });
    button(nextKey, [this] { jumpAnimationKey(true); });
    button(addKey, [this] { toggleAnimationKey(); });
    curveView->scrub = [this](qint64 local) {
        const int index = timeline->selectedEffect;
        if (index >= 0 && index < project.effects.size()) {
            stop();
            seek(project.effects.at(index).start + local);
        }
    };
    curveView->edit = [this](qint64 old, const Keyframe& key) {
        const int index = timeline->selectedEffect;
        if (index < 0 || index >= project.effects.size() || animationProperty->currentIndex() < 0) {
            return;
        }
        auto& effect = project.effects[index];
        auto& keys = effect.channels[animationProperty->currentData().toInt()];
        const auto found = editor::findKey(keys, old);
        if (found == keys.cend() || found->time != old) {
            return;
        }
        keys.removeAt(found - keys.cbegin());
        editor::putKey(keys, key);
        if (old != key.time) {
            seek(effect.start + key.time);
        } else {
            update();
        }
        timeline->update();
    };
    button(import, [this] {
        const auto paths = QFileDialog::getOpenFileNames(&window, tr("导入素材"), {},
            tr("视频和图片 (*.mp4 *.mkv *.mov *.avi *.webm *.flv *.png *.jpg *.jpeg *.bmp *.webp);;所有文件 (*)"));
        for (const auto& path : paths) {
            addLibraryPath(path);
        }
    });
    button(backward, [this] { seek(timeline->position - previewSeekStep); });
    button(forward, [this] { seek(timeline->position + previewSeekStep); });
    button(play, [this] {
        if (timer->isActive()) {
            stop();
            return;
        }
        if (project.duration() <= 0) {
            return;
        }
        if (timeline->position >= project.duration()) {
            seek(0);
        } else if (settingsPreview) {
            seek(timeline->position);
        }
        stopPrime(false);
        playBase = timeline->position;
        clock.restart();
        lastPlayerPosition = -1;
        playheadAnchored = current.slice.asset.image || current.slice.asset.path.isEmpty();
        timer->start();
        if (!current.slice.asset.path.isEmpty() && !current.slice.asset.image && pendingSeek < 0) {
            player->play();
        }
        setEditorButtonIcon(play, icon(HydrocapIcon::Pause), tr("暂停"));
    });
    preview->onPressed = [this](int kind, const QPointF& point) { beginPreviewEdit(kind, point); };
    preview->onMoved = [this](const QPointF& point) { movePreviewEdit(point); };
    preview->onReleased = [this] { endPreviewEdit(); };
    preview->onWheel = [this](int steps) { adjustPreview(steps); };
    preview->onDoubleClicked = [this] {
        const int index = activeSelectedEffect();
        if (index >= 0) {
            editProperties(index);
        }
    };
    button(addVideoTrackButton, [this] { timeline->addVideoTrack(); });
    button(addTrackButton, [this] { timeline->addTrack(); });
    button(cut, [this] { split(); });
    button(join, [this] { merge(); });
    button(erase, [this] { remove(); });
    button(markIn, [this] { timeline->rangeBegin = timeline->position; timeline->update(); });
    button(markOut, [this] { timeline->rangeEnd = timeline->position; timeline->update(); });
    button(undoButton, [this] { (void)undoEdit(); });
    button(redoButton, [this] { (void)redoEdit(); });
    button(saveProjectButton, [this] { saveProjectInteractive(); });
    button(openProjectButton, [this] { openProjectInteractive(); });
    button(subtitleButton, [this] { openSubtitleDialog(); });
    button(exportButton, [this] { exportVideo(); });
    const auto textInputFocused = [] {
        QWidget* focus = QApplication::focusWidget();
        return focus != nullptr
            && (qobject_cast<QLineEdit*>(focus) != nullptr
                || qobject_cast<QAbstractSpinBox*>(focus) != nullptr);
    };
    auto* undoShortcut = new QShortcut(QKeySequence::Undo, &window);
    QObject::connect(undoShortcut, &QShortcut::activated, &window, [this, textInputFocused] {
        if (!textInputFocused()) {
            (void)undoEdit();
        }
    });
    auto* redoShortcut = new QShortcut(QKeySequence::Redo, &window);
    QObject::connect(redoShortcut, &QShortcut::activated, &window, [this, textInputFocused] {
        if (!textInputFocused()) {
            (void)redoEdit();
        }
    });
    // Windows 下 QKeySequence::Redo 已包含 Ctrl+Y；补充不冲突的 Ctrl+Shift+Z 兼容习惯。
    auto* redoShiftZShortcut =
        new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Z), &window);
    QObject::connect(redoShiftZShortcut, &QShortcut::activated, &window, [this, textInputFocused] {
        if (!textInputFocused()) {
            (void)redoEdit();
        }
    });
    auto* saveShortcut = new QShortcut(QKeySequence::Save, &window);
    QObject::connect(saveShortcut, &QShortcut::activated, &window, [this] { saveProjectInteractive(); });
    auto* openShortcut = new QShortcut(QKeySequence::Open, &window);
    QObject::connect(openShortcut, &QShortcut::activated, &window, [this] { openProjectInteractive(); });
    QObject::connect(mediaSearch, &QLineEdit::textChanged, &window, [this] { applyAssetFilter(); });
    QObject::connect(mediaFilter, &QComboBox::currentIndexChanged, &window,
                     [this] { applyAssetFilter(); });
    QObject::connect(assets, &QListWidget::itemDoubleClicked, &window, [this](QListWidgetItem* item) {
        appendAsset(item->data(Qt::UserRole).toString(), project.duration(),
                    timeline->activeVideoTrack);
    });
    QObject::connect(assets, &QListWidget::customContextMenuRequested, &window,
                     [this](const QPoint& pos) {
        auto* item = assets->itemAt(pos);
        if (!item) {
            return;
        }
        const QString path = item->data(Qt::UserRole).toString();
        QMenu menu(&window);
        menu.setObjectName(QStringLiteral("editorAssetMenu"));
        auto* addAtPlayhead = menu.addAction(tr("添加到播放头"));
        addAtPlayhead->setObjectName(QStringLiteral("assetAddAtPlayhead"));
        auto* addAtEnd = menu.addAction(tr("添加到轨道末尾"));
        addAtEnd->setObjectName(QStringLiteral("assetAddAtEnd"));
        menu.addSeparator();
        auto* reload = menu.addAction(tr("重新读取素材信息"));
        reload->setObjectName(QStringLiteral("assetReloadInfo"));
        auto* removeItem = menu.addAction(tr("从素材库移除"));
        removeItem->setObjectName(QStringLiteral("assetRemove"));
        auto* chosen = menu.exec(assets->viewport()->mapToGlobal(pos));
        if (chosen == addAtPlayhead) {
            appendAsset(path, timeline->position, timeline->activeVideoTrack);
        } else if (chosen == addAtEnd) {
            appendAsset(path, project.duration(), timeline->activeVideoTrack);
        } else if (chosen == reload) {
            assetCache.remove(path);
            assetLoaded.remove(path);
            assetFailed.remove(path);
            assetQueued.remove(path);
            queueAssetInfo(path);
        } else if (chosen == removeItem) {
            removeAssetFromLibrary(path);
        }
    });
    QObject::connect(effects, &QListWidget::itemDoubleClicked, &window, [this](QListWidgetItem* item) {
        insertEffect(static_cast<EffectKind>(item->data(Qt::UserRole).toInt()), timeline->position,
                     timeline->activeTrack);
    });
    QObject::connect(zoom, &QSlider::valueChanged, &window, [this](int value) {
        if (timeline->pixelsPerSecond == value) {
            updateKeyframeLanes();
            return;
        }
        double center = 0;
        if (timeline->scroll) {
            center = timeline->scroll->horizontalScrollBar()->value()
                + timeline->scroll->viewport()->width() / 2.0;
        }
        timeline->setZoom(value, center);
        updateKeyframeLanes();
    });
    // 单槽交接给后台转码线程：未消费的旧硬件表面会被立刻覆盖释放，GUI 线程不做同步 toImage() 回读。
    QObject::connect(sink, &QVideoSink::videoFrameChanged, &window,
                     [revision = frameRevision, converter = frameConverter](const QVideoFrame& frame) {
        const auto rev = revision->fetch_add(1, std::memory_order_relaxed) + 1;
        converter->submit(frame, rev);
    }, Qt::DirectConnection);
    QObject::connect(player, &QMediaPlayer::mediaStatusChanged, &window, [this](QMediaPlayer::MediaStatus state) {
        if (state == QMediaPlayer::InvalidMedia || state == QMediaPlayer::StalledMedia
            || state == QMediaPlayer::EndOfMedia) {
            qInfo().noquote() << "[editor] player 状态=" << int(state)
                              << "source=" << player->source();
        }
        if (state != QMediaPlayer::LoadedMedia && state != QMediaPlayer::BufferedMedia) {
            return;
        }
        const QUrl source = player->source();
        // Wait until Qt has returned from the load notification before seeking or starting.
        QMetaObject::invokeMethod(&window, [this, source] {
            if (source != player->source() || pendingSeek < 0 || !proxySource.isEmpty()) {
                return;
            }
            const auto target = std::exchange(pendingSeek, -1);
            if (player->position() != target) {
                player->setPosition(target);
            }
            if (timer->isActive()) {
                player->play();
            } else {
                startPrime(target);
            }
        }, Qt::QueuedConnection);
    });
    QObject::connect(player, &QMediaPlayer::errorOccurred, &window,
                     [this](QMediaPlayer::Error error, const QString& message) {
        qWarning().noquote() << "[editor] player 错误 code=" << int(error)
                             << "message=" << message << "source=" << player->source();
        if (error != QMediaPlayer::NoError) {
            recoverPreview(message);
        }
    });
    QObject::connect(timer, &QTimer::timeout, &window, [this] {
        if (pendingSeek >= 0) {
            clock.restart();
            return;
        }
        if (!current.slice.asset.image && !current.slice.asset.path.isEmpty()) {
            const auto media = player->mediaStatus();
            const bool loading = media == QMediaPlayer::LoadingMedia
                || media == QMediaPlayer::BufferingMedia || media == QMediaPlayer::StalledMedia;
            if (player->playbackState() == QMediaPlayer::PlayingState) {
                const qint64 mapped = std::clamp(
                    current.timelineStart + player->position() - current.slice.in,
                    current.timelineStart,
                    current.timelineStart + std::max<qint64>(0, current.slice.length));
                if (!playheadAnchored) {
                    if (lastPlayerPosition < 0) {
                        lastPlayerPosition = mapped;
                        clock.restart();
                        return;
                    }
                    if (mapped == lastPlayerPosition) {
                        // The player has not produced its first movement yet; hold the
                        // timeline at the start position instead of running ahead of it.
                        clock.restart();
                        return;
                    }
                    lastPlayerPosition = mapped;
                    playBase = mapped;
                    clock.restart();
                    playheadAnchored = true;
                } else {
                    // QMediaPlayer reports its position in coarse (and sometimes
                    // buffered) steps. If the timeline is rebased to every sample, the
                    // playhead jumps backwards/forwards by the reporting interval. Run
                    // from the monotonic clock and only correct really large drift.
                    const qint64 predicted = playBase + clock.elapsed();
                    if (mapped > predicted + 250 || mapped + 1000 < predicted) {
                        playBase = mapped;
                        clock.restart();
                    }
                }
            } else if (loading) {
                clock.restart();
                return;
            }
        }
        const auto position = playBase + clock.elapsed();
        if (position >= project.duration()) {
            stop();
            seek(project.duration());
        } else if (current.slice.length <= 0
                   || position >= current.timelineStart + current.slice.length) {
            const auto hit = previewHit(previewProject(), position);
            if (hit.slice.length > 0) {
                seek(position);
            } else {
                timeline->position = position;
                if (!current.slice.asset.path.isEmpty() || !lastFrame.isNull()) {
                    current = {};
                    lastFrame = {};
                    pendingSeek = -1;
                    displayedRevision = frameRevision->load(std::memory_order_relaxed);
                    player->pause();
                    player->setSource({});
                    refreshPreview();
                }
                updatePlayhead();
            }
        } else {
            timeline->position = position;
            updatePlayhead();
        }
    });
    QObject::connect(exportTimer, &QTimer::timeout, &window, [this] {
        status->setText(tr("正在导出 %1%").arg(exportProgress.load()));
    });
    QObject::connect(exportWatcher, &QFutureWatcher<QString>::finished, &window, [this] {
        exportTimer->stop();
        setEditorButtonIcon(exportButton, icon(HydrocapIcon::Download), tr("导出…"));
        exportButton->setText(tr("导出…"));
        exportButton->setEnabled(true);
        const auto error = exportWatcher->result();
        qInfo().noquote() << "[editor] 导出线程结束 path=" << exportPath
                          << "error=" << error;
        if (error.isEmpty()) {
            status->setText(tr("已导出 %1").arg(QDir::toNativeSeparators(exportPath)));
        } else if (error == QObject::tr("已取消导出。")) {
            status->setText(error);
        } else if (!mediaSuspended) {
            status->clear();
            showErrorNotice(&window, tr("导出未完成"), error);
        }
    });
    timeline->seek = [this](qint64 position) { seek(position); };
    timeline->stopPlayback = [this] { stop(); };
    timeline->addMedia = [this](const QString& path, qint64 position, int track) {
        appendAsset(path, position, track);
    };
    timeline->mediaLength = [this](const QString& path) { return assetLength(path); };
    timeline->addEffect = [this](EffectKind kind, qint64 position, int track) {
        return insertEffect(kind, position, track);
    };
    timeline->addEffects = [this](const QVector<Effect>& planned) {
        return insertDroppedEffects(planned);
    };
    timeline->configureDrop = [this](const Timeline::DropRequest& request) {
        configureDroppedItem(request);
    };
    assets->setConfigureDropTarget(timeline);
    effects->setConfigureDropTarget(timeline);
    timeline->removeSelection = [this] { remove(); };
    timeline->cutAt = [this](qint64 time, int row) { cutAt(time, row); };
    timeline->editClip = [this](int index) { editClip(index); };
    timeline->finishTrim = [this] { fitEffectsToDuration(); };
    timeline->editEffect = [this](int index) { editProperties(index); };
    timeline->editAnimation = [this] { showAnimationPanel(); };
    timeline->showKeyframeLane = [this] { keyframeLaneToggle->setChecked(true); };
    timeline->changed = [this] { update(); };
    button(selectTool, [this] { timeline->setTool(Timeline::Tool::Select); });
    button(scissorsTool, [this] { timeline->setTool(Timeline::Tool::Scissors); });
    update();
}

HydrocapEditorWindow::Workspace::~Workspace()
{
    if (settingsWindow) {
        settingsWindow->mayClose = {};
        settingsWindow->hide();
        QObject::disconnect(settingsWindow, nullptr, &window, nullptr);
    }
    qInfo().noquote() << "[editor] Workspace 析构开始 exportRunning=" << exportWatcher->isRunning()
                      << "assetRunning=" << assetWatcher->isRunning()
                      << "proxyRunning=" << (proxyWatcher != nullptr && proxyWatcher->isRunning());
    cancelled.store(true);
    exportWatcher->waitForFinished();
    assetWatcher->waitForFinished();
    if (proxyCancel) {
        proxyCancel->store(true);
    }
    if (proxyWatcher != nullptr && proxyWatcher->isRunning()) {
        proxyWatcher->waitForFinished();
    }
    for (auto* sender : {static_cast<QObject*>(player), static_cast<QObject*>(sink),
                         static_cast<QObject*>(timer), static_cast<QObject*>(previewTimer),
                         static_cast<QObject*>(exportTimer),
                         static_cast<QObject*>(exportWatcher),
                         static_cast<QObject*>(assetWatcher),
                         static_cast<QObject*>(proxyWatcher)}) {
        QObject::disconnect(sender, nullptr, &window, nullptr);
    }
    player->stop();
    player->setSource({});
    if (frameConverter) {
        frameConverter->stop();
    }
    qInfo().noquote() << "[editor] Workspace 析构完成";
}

void HydrocapEditorWindow::Workspace::releaseMedia()
{
    // 编辑器窗口会复用：保留时间线和草稿，但关窗不能只暂停播放，否则预览仍持有文件。
    mediaSuspended = true;
    pendingSeek = -1;
    stop();
    previewTimer->stop();
    if (frameConverter) {
        const auto floorRev = frameRevision->fetch_add(1, std::memory_order_relaxed) + 1;
        frameConverter->clear(floorRev, /*pauseAccepting=*/true);
        displayedRevision = floorRev;
    }
    player->stop();
    player->setSource({});
    sink->setVideoFrame({});
    if (frameConverter) {
        const auto floorRev = frameRevision->fetch_add(1, std::memory_order_relaxed) + 1;
        frameConverter->clear(floorRev, /*pauseAccepting=*/true);
        displayedRevision = floorRev;
    }
    lastFrame = {};
    current = {};
    cancelProxy();
    exportTimer->stop();
    cancelled.store(true);
    exportWatcher->waitForFinished();
    assetWatcher->waitForFinished();
}

void HydrocapEditorWindow::Workspace::addLibraryPath(const QString& path)
{
    if (path.isEmpty()) {
        return;
    }
    const QString normalized = normalizedAssetPath(path);
    if (assetCache.contains(normalized)) {
        return;
    }
    const QString suffix = QFileInfo(normalized).suffix().toLower();
    const bool image = QStringList{QStringLiteral("png"), QStringLiteral("jpg"),
                                   QStringLiteral("jpeg"), QStringLiteral("bmp"),
                                   QStringLiteral("webp")}.contains(suffix);
    auto* item = new QListWidgetItem(QFileInfo(normalized).fileName(), assets);
    item->setData(Qt::UserRole, normalized);
    item->setData(assetKindRole, image ? 2 : 1);
    item->setData(assetMetaRole, tr("正在读取…"));
    item->setSizeHint(QSize(0, 84));
    item->setToolTip(QDir::toNativeSeparators(normalized));
    assetCache.insert(normalized, {});
    assetLoaded.remove(normalized);
    assetFailed.remove(normalized);
    applyAssetFilter();
    queueAssetInfo(normalized);
}

void HydrocapEditorWindow::Workspace::queueAssetInfo(const QString& path)
{
    if (path.isEmpty() || !assetCache.contains(path) || assetLoaded.contains(path)
        || assetFailed.contains(path) || assetQueued.contains(path)) {
        return;
    }
    assetQueued.insert(path);
    assetQueue.enqueue(path);
    loadNextAsset();
}

void HydrocapEditorWindow::Workspace::loadNextAsset()
{
    if (mediaSuspended || assetLoading) {
        return;
    }
    while (!assetQueue.isEmpty()) {
        const QString path = assetQueue.dequeue();
        if (!assetCache.contains(path)) {
            assetQueued.remove(path);
            continue;
        }
        assetLoading = true;
        assetWatcher->setFuture(QtConcurrent::run([path] {
            AssetLoadResult result;
            result.path = path;
            result.asset = inspectAsset(path, false);
            result.thumbnail = makeAssetThumbnail(path, result.asset.image);
            return result;
        }));
        return;
    }
}

void HydrocapEditorWindow::Workspace::finishAssetInfo()
{
    const AssetLoadResult result = assetWatcher->result();
    assetQueued.remove(result.path);
    if (assetCache.contains(result.path)) {
        Asset asset = result.asset;
        if (asset.length <= 0) {
            if (mediaSuspended) {
                assetLoading = false;
                queueAssetInfo(result.path);
                return;
            }
            // 进程内探测失败或容器信息不完整；在 GUI 线程回退给播放器再探测一次时长。
            asset = inspectAsset(result.path, true);
        }
        if (asset.length > 0) {
            assetCache[result.path] = asset;
            assetLoaded.insert(result.path);
            assetFailed.remove(result.path);
            refreshAssetItem(result.path, asset, result.thumbnail);
        } else {
            assetFailed.insert(result.path);
            assetCache[result.path] = {};
            refreshAssetItem(result.path, {}, QImage());
            showErrorNotice(&window, tr("无法读取素材"), QDir::toNativeSeparators(result.path));
        }
    }
    assetLoading = false;
    loadNextAsset();
}

void HydrocapEditorWindow::Workspace::refreshAssetItem(const QString& path, const Asset& asset,
                                                     const QImage& thumbnail)
{
    for (int row = 0; row < assets->count(); ++row) {
        auto* item = assets->item(row);
        if (item->data(Qt::UserRole).toString() != path) {
            continue;
        }
        if (!thumbnail.isNull()) {
            item->setData(assetThumbRole, thumbnail);
        }
        if (asset.length > 0) {
            item->setData(assetMetaRole, assetMetaText(asset));
            item->setData(assetKindRole, asset.image ? 2 : 1);
            item->setToolTip(QDir::toNativeSeparators(path) + QLatin1Char('\n')
                             + assetMetaText(asset) + QLatin1Char('\n')
                             + tr("右键拖放可先设置保留区间"));
        } else {
            item->setData(assetMetaRole, tr("无法读取素材信息"));
            item->setToolTip(QDir::toNativeSeparators(path) + QLatin1Char('\n')
                             + tr("无法读取素材信息"));
        }
    }
    applyAssetFilter();
}

void HydrocapEditorWindow::Workspace::removeAssetFromLibrary(const QString& path)
{
    const QString normalized = normalizedAssetPath(path);
    assetCache.remove(normalized);
    assetLoaded.remove(normalized);
    assetFailed.remove(normalized);
    assetQueued.remove(normalized);
    for (int index = assetQueue.size() - 1; index >= 0; --index) {
        if (assetQueue[index] == normalized) {
            assetQueue.removeAt(index);
        }
    }
    for (int row = assets->count() - 1; row >= 0; --row) {
        if (assets->item(row)->data(Qt::UserRole).toString() == normalized) {
            delete assets->takeItem(row);
        }
    }
    applyAssetFilter();
}

void HydrocapEditorWindow::Workspace::applyAssetFilter()
{
    if (!assets || !mediaSearch || !mediaFilter) {
        return;
    }
    const QString query = mediaSearch->text().trimmed();
    const int filter = mediaFilter->currentIndex();
    for (int row = 0; row < assets->count(); ++row) {
        auto* item = assets->item(row);
        const int kind = item->data(assetKindRole).toInt();
        const bool kindOk = filter == 0 || (filter == 1 && kind != 2)
            || (filter == 2 && kind == 2);
        const bool textOk = query.isEmpty()
            || item->text().contains(query, Qt::CaseInsensitive);
        item->setHidden(!(kindOk && textOk));
    }
}

void HydrocapEditorWindow::Workspace::open(const QString& path, const QString& directory)
{
    qInfo().noquote() << "[editor] 打开录制 path=" << path << "directory=" << directory;
    const bool reopening = std::exchange(mediaSuspended, false);
    if (frameConverter) {
        frameConverter->resume();
    }
    previewTimer->start();
    const QString sourcePath = path.isEmpty() ? QString() : normalizedAssetPath(path);
    if (!directory.isEmpty()) {
        for (const auto& file : QDir(directory).entryInfoList(
                 {QStringLiteral("*.mp4"), QStringLiteral("*.mov"), QStringLiteral("*.mkv"),
                  QStringLiteral("*.avi"), QStringLiteral("*.webm"), QStringLiteral("*.flv"),
                  QStringLiteral("*.png"), QStringLiteral("*.jpg"), QStringLiteral("*.jpeg"),
                  QStringLiteral("*.bmp"), QStringLiteral("*.webp")},
                 QDir::Files, QDir::Time)) {
            addLibraryPath(file.absoluteFilePath());
        }
    }
    if (!sourcePath.isEmpty()) {
        addLibraryPath(sourcePath);
    }
    qInfo().noquote() << "[editor] 媒体库就绪 count=" << assetCache.size()
                      << "library=" << assets->count();
    loadNextAsset();
    if (original == sourcePath && !project.clips.isEmpty()) {
        if (reopening) {
            seek(timeline->position);
        }
        return;
    }
    if (!closeSettings()) {
        return;
    }
    stop();
    const QScopedValueRollback historyGuard(suppressHistory, true);
    if (!original.isEmpty()) {
        drafts.insert(original, project);
    }
    project = drafts.value(sourcePath);
    original = sourcePath;
    projectFilePath.clear();
    timeline->selectedClips.clear();
    timeline->selectedEffect = -1;
    timeline->activeTrack = 0;
    timeline->activeVideoTrack = 0;
    timeline->rangeBegin = timeline->rangeEnd = -1;
    if (!sourcePath.isEmpty() && project.clips.isEmpty()) {
        qInfo().noquote() << "[editor] 空项目自动追加素材";
        appendAsset(sourcePath, 0, 0);
        seek(0);
    } else if (!project.clips.isEmpty()) {
        seek(0);
    } else {
        // 空项目：不自动加入素材，清掉上一段项目留下的预览与播放源。
        timeline->position = 0;
        current = {};
        lastFrame = {};
        pendingSeek = -1;
        renderedPosition = -1;
        cancelProxy();
        player->setSource({});
        status->clear();
        if (timeline->scroll) {
            timeline->scroll->horizontalScrollBar()->setValue(0);
        }
        update();
    }
    history.reset(captureSnapshot(project));
    updateHistoryButtons();
    fitTimelineZoom(sourcePath);
    qInfo().noquote() << "[editor] 打开录制完成 clips=" << project.clips.size()
                      << "duration=" << project.duration();
}

void HydrocapEditorWindow::Workspace::relayout()
{
    if (timeline) {
        timeline->updateGeometryForDuration();
    }
}

void HydrocapEditorWindow::Workspace::fitTimelineZoom(const QString& source)
{
    if (source.isEmpty() || zoomFitted.contains(source)) {
        return;
    }
    const int initialZoom = timeline->pixelsPerSecond;
    QTimer::singleShot(0, &window, [this, source, initialZoom] {
        if (original != source || zoomFitted.contains(source)) {
            return;
        }
        zoomFitted.insert(source);
        const qint64 duration = project.duration();
        if (duration <= 0 || !timeline->scroll) {
            return;
        }
        if (timeline->pixelsPerSecond != initialZoom) {
            return;
        }
        const int viewport = timeline->scroll->viewport()->width();
        const double room = std::max(100, viewport - Timeline::gutter - 80);
        const int fit = int(std::clamp<qint64>(
            qRound64(room * 1000.0 / duration), 12, 600));
        if (timeline->pixelsPerSecond != fit) {
            timeline->setZoom(fit, Timeline::gutter);
        }
    });
}

qint64 HydrocapEditorWindow::Workspace::assetLength(const QString& path)
{
    if (path.isEmpty()) {
        return 0;
    }
    const QString normalized = normalizedAssetPath(path);
    auto& asset = assetCache[normalized];
    if (asset.length <= 0) {
        const Asset inspected = inspectAsset(normalized);
        if (inspected.length > 0) {
            asset = inspected;
            refreshAssetItem(normalized, asset, QImage());
        }
    }
    return asset.length;
}

void HydrocapEditorWindow::Workspace::appendAsset(
    const QString& path, qint64 position, int track,
    std::optional<std::pair<qint64, qint64>> retained)
{
    qInfo().noquote() << "[editor] 追加素材 path=" << path << "position=" << position
                      << "track=" << track;
    const int targetTrack = std::clamp(track, 0, int(project.videoTracks.size()) - 1);
    const QString normalized = normalizedAssetPath(path);
    auto& asset = assetCache[normalized];
    if (asset.length <= 0) {
        const Asset inspected = inspectAsset(normalized);
        if (inspected.length > 0) {
            asset = inspected;
            refreshAssetItem(normalized, asset, QImage());
        }
    }
    if (asset.length <= 0) {
        qWarning().noquote() << "[editor] 无法读取素材 path=" << normalized;
        showErrorNotice(&window, tr("剪辑提示"), tr("无法读取该素材的画面或时长。"));
        return;
    }
    const qint64 in = retained ? retained->first : 0;
    const qint64 out = retained ? retained->second : asset.length;
    if (in < 0 || in >= out || out > asset.length) {
        return;
    }
    const qint64 length = out - in;
    const qint64 latestStart = std::max<qint64>(0, qint64(24 * 3600000) - length);
    qint64 target = std::clamp<qint64>(position, 0, latestStart);
    if (retained) {
        // A configured drop is committed at exactly the validated preview spot.
        // Do not ripple clips or choose another track if it is no longer free.
        if (track != targetTrack || position != target) {
            return;
        }
        for (const auto& clip : project.clips) {
            if (clip.track == targetTrack && target < clip.end() && target + length > clip.start) {
                return;
            }
        }
    } else {
        const int covering = project.clipIndexAt(target, targetTrack);
        if (covering >= 0) {
            target = project.clips[covering].end();
        }
        qint64 nextStart = std::numeric_limits<qint64>::max();
        for (const auto& clip : project.clips) {
            if (clip.track == targetTrack && clip.start >= target) {
                nextStart = std::min(nextStart, clip.start);
            }
        }
        if (nextStart < target + length) {
            const qint64 shift = target + length - nextStart;
            for (auto& clip : project.clips) {
                if (clip.track == targetTrack && clip.start >= nextStart) {
                    clip.start += shift;
                }
            }
        }
    }
    Clip clip{{Slice{asset, in, length}}};
    clip.start = target;
    clip.track = targetTrack;
    clip.settingsId = newSettingsId();
    project.clips.append(clip);
    timeline->activeVideoTrack = targetTrack;
    timeline->selectedClips = {int(project.clips.size()) - 1};
    timeline->selectedEffect = -1;
    status->clear();
    update();
    qInfo().noquote() << "[editor] 素材已追加 path=" << normalized
                      << "start=" << clip.start << "length=" << length
                      << "clips=" << project.clips.size();
}

void HydrocapEditorWindow::Workspace::seek(qint64 position)
{
    timeline->position = std::clamp(position, qint64(0), project.duration());
    if (settingsPreview) settingsPreview->position = timeline->position;
    loadPreviewFrame(previewProject(), timeline->position);
    update();
}

Hit HydrocapEditorWindow::Workspace::previewHit(const Project& source, qint64 position) const
{
    const auto duration = source.duration();
    if (&source != &project && position >= duration && position < project.duration()) {
        return {};
    }
    return source.at(std::min(position, duration - 1));
}

void HydrocapEditorWindow::Workspace::loadPreviewFrame(const Project& source, qint64 position)
{
    stopPrime(false);
    const auto hit = previewHit(source, position);
    const bool newMedia = hit.slice.asset.path != current.slice.asset.path;
    if (newMedia) {
        qInfo().noquote() << "[editor] 预览切换素材 path=" << hit.slice.asset.path
                          << "position=" << position
                          << "image=" << hit.slice.asset.image;
    }
    current = hit;
    playBase = position;
    clock.restart();
    lastPlayerPosition = -1;
    playheadAnchored = hit.slice.asset.image || hit.slice.asset.path.isEmpty();
    if (newMedia) {
        pendingSeek = -1;
        lastFrame = {};
        cancelProxy();
        status->clear();
        player->setSource({});
        if (frameConverter) {
            const auto floorRev = frameRevision->fetch_add(1, std::memory_order_relaxed) + 1;
            frameConverter->clear(floorRev, /*pauseAccepting=*/false);
            displayedRevision = floorRev;
        } else {
            displayedRevision = frameRevision->load(std::memory_order_relaxed);
        }
    }
    if (hit.slice.asset.image && lastFrame.isNull()) {
        QImageReader reader(hit.slice.asset.path);
        reader.setAutoTransform(true);
        lastFrame = reader.read();
    } else if (!hit.slice.asset.image && !hit.slice.asset.path.isEmpty()) {
        if (frameConverter) {
            frameConverter->resume();
        }
        const qint64 local = hit.slice.in + position - hit.timelineStart;
        if (player->source().isEmpty()) {
            pendingSeek = local;
            const QString path = proxyPaths.value(hit.slice.asset.path, hit.slice.asset.path);
            qInfo().noquote() << "[editor] 设置预览源 source=" << path << "seek=" << local;
            player->setSource(QUrl::fromLocalFile(path));
        } else if (pendingSeek >= 0) {
            pendingSeek = local;
        } else {
            player->setPosition(local);
        }
    }
}

const Project& HydrocapEditorWindow::Workspace::previewProject() const
{
    return settingsPreview && settingsPreview->draft ? *settingsPreview->draft : project;
}

qint64 HydrocapEditorWindow::Workspace::previewPosition() const
{
    return settingsPreview && settingsPreview->draft && !timer->isActive()
        ? settingsPreview->position : timeline->position;
}

void HydrocapEditorWindow::Workspace::beginSettingsPreview()
{
    if (settingsPreview) {
        return;
    }
    settingsPreview = SettingsPreview{std::nullopt, timeline->position, current,
                                      timeline->position, lastFrame, status->text()};
}

void HydrocapEditorWindow::Workspace::placeSettingsWindow(QDialog& dialog)
{
    // 不再居中挡住正在试调的画面。优先贴在主预览左边；空间不足时选择遮挡最少的一边。
    if (const auto* screen = window.screen()) {
        QRect picture(preview->mapToGlobal(QPoint()), preview->size());
        const QPixmap pixmap = preview->pixmap();
        if (!pixmap.isNull()) {
            const QSize size = pixmap.deviceIndependentSize().toSize().boundedTo(picture.size());
            picture = QRect(QPoint(), size);
            picture.moveCenter(preview->mapToGlobal(preview->rect().center()));
        }
        const auto available = screen->availableGeometry();
        constexpr int gap = 24;
        const QSize footprint = dialog.size() + QSize(gap, gap);
        const auto candidate = [&](int x, int y) {
            return QRect(QPoint(std::clamp(x, available.left(),
                                          std::max(available.left(), available.right() + 1 - footprint.width())),
                                std::clamp(y, available.top(),
                                          std::max(available.top(), available.bottom() + 1 - footprint.height()))),
                         footprint);
        };
        const std::array choices{
            candidate(picture.left() - footprint.width(), picture.top()),
            candidate(picture.right() + 1, picture.top()),
            candidate(picture.left(), picture.bottom() + 1),
            candidate(picture.left(), picture.top() - footprint.height()),
        };
        const auto overlap = [&](const QRect& rect) {
            const auto area = picture.intersected(rect);
            return area.width() * area.height();
        };
        const auto best = std::min_element(choices.cbegin(), choices.cend(), [&](const QRect& a, const QRect& b) {
            return overlap(a) < overlap(b);
        });
        dialog.move(best->topLeft());
    }
}

void HydrocapEditorWindow::Workspace::showSettingsPreview(Project draft, qint64 position)
{
    auto& trial = *settingsPreview;
    const auto previous = previewPosition();
    const auto next = draft.at(std::min(position, draft.duration() - 1));
    const bool sameFrame = next.slice.asset.path == current.slice.asset.path
        && next.slice.in + position - next.timelineStart == current.slice.in + previous - current.timelineStart;
    trial.position = position;
    trial.draft = std::move(draft);
    if (!sameFrame || lastFrame.isNull()) {
        loadPreviewFrame(*trial.draft, position);
    } else {
        current = next;
    }
    refreshPreview();
}

void HydrocapEditorWindow::Workspace::endSettingsPreview()
{
    auto trial = std::exchange(settingsPreview, std::nullopt);
    if (!trial) {
        return;
    }
    const qint64 position = std::clamp(timeline->position, qint64(0), project.duration());
    const auto target = project.at(std::min(position, project.duration() - 1));
    const bool restoreFrame = target.slice.asset.path == trial->originalHit.slice.asset.path
        && target.slice.in + position - target.timelineStart
            == trial->originalHit.slice.in + trial->originalPosition - trial->originalHit.timelineStart;
    seek(position);
    if (restoreFrame && !trial->originalFrame.isNull()) {
        lastFrame = std::move(trial->originalFrame);
        displayedRevision = frameRevision->load(std::memory_order_relaxed);
        refreshPreview();
    }
    status->setText(trial->originalStatus);
}

void HydrocapEditorWindow::Workspace::recoverPreview(const QString& message)
{
    qWarning().noquote() << "[editor] 预览错误 path=" << current.slice.asset.path
                         << "message=" << message
                         << "playerSource=" << player->source().toString()
                         << "proxySource=" << proxySource;
    const QString path = current.slice.asset.path;
    if (mediaSuspended || path.isEmpty() || current.slice.asset.image || player->source().isEmpty()
        || !proxySource.isEmpty()) {
        return;
    }
    if (proxyPaths.contains(path) || failedPreviews.contains(path) || !proxyDirectory.isValid()) {
        pendingSeek = -1;
        stop();
        showErrorNotice(&window, tr("剪辑提示"), tr("预览失败：%1").arg(message));
        return;
    }

    proxySource = path;
    proxyOutput = proxyDirectory.filePath(QStringLiteral("preview-%1.mp4").arg(++proxySerial));
    const int generation = ++proxyGeneration;
    proxyWatcher->setProperty("proxyGeneration", generation);
    proxyCancel->store(false);
    proxyError->clear();
    qInfo().noquote() << "[editor] 启动兼容预览转码 path=" << path
                      << "output=" << proxyOutput;
    pendingSeek = current.slice.in + previewPosition() - current.timelineStart;
    lastFrame = {};
    displayedRevision = frameRevision->load(std::memory_order_relaxed);
    status->setText(tr("正在生成兼容预览…"));
    preview->setText(tr("正在生成兼容预览…"));
    const QString destination = proxyOutput;
    const auto cancel = proxyCancel;
    const auto error = proxyError;
    proxyWatcher->setFuture(QtConcurrent::run([path, destination, cancel, error] {
        std::string message;
        const bool ok = media::HydrocapMediaEngine::makePreviewProxy(
            path.toStdString(), destination.toStdString(),
            [cancel] { return cancel->load(); }, &message);
        *error = message;
        return ok;
    }));
}

void HydrocapEditorWindow::Workspace::finishProxy(bool success, const QString& detail)
{
    qInfo().noquote() << "[editor] 兼容预览结果 success=" << success
                      << "source=" << proxySource << "detail=" << detail;
    const QString source = std::exchange(proxySource, {});
    const QString output = std::exchange(proxyOutput, {});
    if (source.isEmpty() || source != current.slice.asset.path) {
        if (!output.isEmpty()) {
            QFile::remove(output);
        }
        if (status->text().contains(tr("正在生成兼容预览"))) {
            status->clear();
        }
        return;
    }
    if (!success || QFileInfo(output).size() <= 0) {
        qWarning().noquote() << "[editor] 兼容预览失败 source=" << source
                             << "output=" << output << "detail=" << detail;
        failedPreviews.insert(source);
        QFile::remove(output);
        pendingSeek = -1;
        stop();
        const QString reason = detail.isEmpty() ? tr("媒体库无法解码该录制。") : detail;
        status->clear();
        showErrorNotice(&window, tr("剪辑提示"), tr("兼容预览失败：%1").arg(reason));
        preview->setText(tr("无法解码此素材"));
        return;
    }
    proxyPaths.insert(source, output);
    qInfo().noquote() << "[editor] 兼容预览就绪 source=" << source << "output=" << output;
    pendingSeek = current.slice.in + previewPosition() - current.timelineStart;
    status->setText(tr("正在使用兼容预览"));
    player->setSource(QUrl::fromLocalFile(output));
}

void HydrocapEditorWindow::Workspace::cancelProxy()
{
    if (proxySource.isEmpty()) {
        return;
    }
    ++proxyGeneration;
    proxyCancel->store(true);
    if (proxyWatcher != nullptr && proxyWatcher->isRunning()) {
        proxyWatcher->waitForFinished();
    }
    proxySource.clear();
    proxyOutput.clear();
    proxyCancel->store(false);
    proxyError->clear();
    if (status->text().contains(tr("正在生成兼容预览"))) {
        status->clear();
    }
}

void HydrocapEditorWindow::Workspace::stop()
{
    qDebug().noquote() << "[editor] stop() playerState=" << int(player->playbackState());
    stopPrime(false);
    if (settingsPreview && timer->isActive()) settingsPreview->position = timeline->position;
    timer->stop();
    player->pause();
    setEditorButtonIcon(play, icon(HydrocapIcon::Play), tr("播放"));
    updateAnimationPanel();
}

void HydrocapEditorWindow::Workspace::startPrime(qint64 target)
{
    if (timer->isActive() || priming) {
        return;
    }
    priming = true;
    primeTarget = target;
    const int generation = ++primeGeneration;
    audioOutput->setMuted(true);
    player->play();
    QTimer::singleShot(4000, &window, [this, generation] {
        if (!priming || generation != primeGeneration) {
            return;
        }
        stopPrime(true);
    });
}

void HydrocapEditorWindow::Workspace::stopPrime(bool restorePosition)
{
    if (!priming) {
        return;
    }
    priming = false;
    ++primeGeneration;
    if (!timer->isActive()) {
        player->pause();
        if (restorePosition && primeTarget >= 0) {
            player->setPosition(primeTarget);
        }
    }
    audioOutput->setMuted(false);
}

void HydrocapEditorWindow::Workspace::update()
{
    timeline->updateGeometryForDuration();
    timeline->update();
    const auto at = previewPosition();
    const auto& rendering = previewProject();
    const auto hit = previewHit(rendering, at);
    const bool interacting = timeline->isDragging() || timeline->isScrubbing();
    if (!interacting && (hit.slice.asset.path != current.slice.asset.path
                         || hit.slice.in != current.slice.in
                         || hit.timelineStart != current.timelineStart)) {
        loadPreviewFrame(rendering, at);
    }
    paintedPosition = timeline->position;
    updatePlayhead();
    if (!interacting) {
        refreshPreview();
        recordUndoPoint();
    } else {
        updatePreviewHandles();
    }
}

void HydrocapEditorWindow::Workspace::recordUndoPoint()
{
    if (suppressHistory || settingsPreview.has_value() || timeline == nullptr
        || timeline->isDragging() || timeline->isScrubbing() || previewDragEffect >= 0) {
        return;
    }
    if (history.commit(captureSnapshot(project))) {
        updateHistoryButtons();
    }
}

void HydrocapEditorWindow::Workspace::updateHistoryButtons()
{
    if (undoButton != nullptr) {
        undoButton->setEnabled(history.canUndo());
    }
    if (redoButton != nullptr) {
        redoButton->setEnabled(history.canRedo());
    }
}

bool HydrocapEditorWindow::Workspace::undoEdit()
{
    if (!history.canUndo()) {
        return false;
    }
    stop();
    previewDragEffect = -1;
    if (!closeSettings()) {
        return false;
    }
    ProjectSnapshot snapshot;
    if (!history.undo(snapshot)) {
        return false;
    }
    const QScopedValueRollback historyGuard(suppressHistory, true);
    applySnapshot(project, snapshot);
    const qint64 total = project.duration();
    if (timeline->rangeBegin >= 0) {
        timeline->rangeBegin = std::clamp<qint64>(timeline->rangeBegin, 0, total);
    }
    if (timeline->rangeEnd >= 0) {
        timeline->rangeEnd = std::clamp<qint64>(timeline->rangeEnd, 0, total);
    }
    timeline->selectedClips.clear();
    timeline->selectedEffect = -1;
    timeline->activeVideoTrack = std::clamp(timeline->activeVideoTrack, 0,
                                            std::max(0, int(project.videoTracks.size()) - 1));
    timeline->activeTrack = std::clamp(timeline->activeTrack, 0,
                                       std::max(0, int(project.tracks.size()) - 1));
    timeline->resetHover();
    seek(std::clamp<qint64>(timeline->position, 0, total));
    updateHistoryButtons();
    status->setText(tr("已撤销"));
    return true;
}

bool HydrocapEditorWindow::Workspace::redoEdit()
{
    if (!history.canRedo()) {
        return false;
    }
    stop();
    previewDragEffect = -1;
    if (!closeSettings()) {
        return false;
    }
    ProjectSnapshot snapshot;
    if (!history.redo(snapshot)) {
        return false;
    }
    const QScopedValueRollback historyGuard(suppressHistory, true);
    applySnapshot(project, snapshot);
    const qint64 total = project.duration();
    if (timeline->rangeBegin >= 0) {
        timeline->rangeBegin = std::clamp<qint64>(timeline->rangeBegin, 0, total);
    }
    if (timeline->rangeEnd >= 0) {
        timeline->rangeEnd = std::clamp<qint64>(timeline->rangeEnd, 0, total);
    }
    timeline->selectedClips.clear();
    timeline->selectedEffect = -1;
    timeline->activeVideoTrack = std::clamp(timeline->activeVideoTrack, 0,
                                            std::max(0, int(project.videoTracks.size()) - 1));
    timeline->activeTrack = std::clamp(timeline->activeTrack, 0,
                                       std::max(0, int(project.tracks.size()) - 1));
    timeline->resetHover();
    seek(std::clamp<qint64>(timeline->position, 0, total));
    updateHistoryButtons();
    status->setText(tr("已重做"));
    return true;
}

void HydrocapEditorWindow::Workspace::saveProjectInteractive()
{
    const QFileInfo source(original);
    const QString suggested = !projectFilePath.isEmpty() ? projectFilePath
        : !original.isEmpty()
            ? source.dir().filePath(source.completeBaseName() + QStringLiteral(".hcap.json"))
            : QStringLiteral("project.hcap.json");
    QString target = QFileDialog::getSaveFileName(
        &window, tr("保存剪辑工程"), suggested, tr("Hydrocap 工程 (*.hcap.json);;JSON (*.json)"),
        nullptr, QFileDialog::DontUseNativeDialog);
    if (target.isEmpty()) {
        return;
    }
    if (!target.endsWith(QStringLiteral(".hcap.json"), Qt::CaseInsensitive)
        && !target.endsWith(QStringLiteral(".json"), Qt::CaseInsensitive)) {
        target += QStringLiteral(".hcap.json");
    }
    QString error;
    if (!saveProjectFile(target, &error)) {
        showErrorNotice(&window, tr("工程保存失败"), error);
    }
}

void HydrocapEditorWindow::Workspace::openProjectInteractive()
{
    const QString startDir = !original.isEmpty() ? QFileInfo(original).absolutePath() : QString();
    const QString chosen = QFileDialog::getOpenFileName(
        &window, tr("打开剪辑工程"), startDir, tr("Hydrocap 工程 (*.hcap.json);;JSON (*.json)"),
        nullptr, QFileDialog::DontUseNativeDialog);
    if (chosen.isEmpty()) {
        return;
    }
    QString error;
    if (!loadProjectFile(chosen, &error)) {
        showErrorNotice(&window, tr("工程加载失败"), error);
    }
}

bool HydrocapEditorWindow::Workspace::saveProjectFile(const QString& filePath, QString* error)
{
    if (!saveProjectJson(project, original, filePath, error)) {
        return false;
    }
    projectFilePath = filePath;
    status->setText(tr("已保存工程 %1").arg(QDir::toNativeSeparators(filePath)));
    return true;
}

bool HydrocapEditorWindow::Workspace::loadProjectFile(const QString& filePath, QString* error)
{
    Project loaded;
    QString loadedOriginal;
    if (!loadProjectJson(filePath, loaded, loadedOriginal, error)) {
        return false;
    }
    stop();
    if (!closeSettings()) {
        if (error != nullptr) {
            *error = tr("请先关闭或保存未完成的属性编辑。");
        }
        return false;
    }
    const QScopedValueRollback historyGuard(suppressHistory, true);
    project = std::move(loaded);
    original = loadedOriginal;
    projectFilePath = filePath;
    for (const auto& clip : project.clips) {
        for (const auto& slice : clip.slices) {
            if (!slice.asset.path.isEmpty()) {
                const QString normalized = normalizedAssetPath(slice.asset.path);
                if (QFileInfo::exists(normalized)) {
                    addLibraryPath(normalized);
                }
                assetCache.insert(normalized, slice.asset);
            }
        }
    }
    timeline->selectedClips.clear();
    timeline->selectedEffect = -1;
    timeline->activeTrack = 0;
    timeline->activeVideoTrack = 0;
    timeline->rangeBegin = timeline->rangeEnd = -1;
    timeline->resetHover();
    seek(0);
    history.reset(captureSnapshot(project));
    updateHistoryButtons();
    status->setText(tr("已打开工程 %1").arg(QDir::toNativeSeparators(filePath)));
    return true;
}

void HydrocapEditorWindow::Workspace::openSubtitleDialog()
{
    QString targetPath = original;
    if (targetPath.isEmpty()) {
        for (const auto& clip : project.clips) {
            for (const auto& slice : clip.slices) {
                if (!slice.asset.image && !slice.asset.path.isEmpty()) {
                    targetPath = slice.asset.path;
                    break;
                }
            }
            if (!targetPath.isEmpty()) {
                break;
            }
        }
    }
    if (targetPath.isEmpty() || !QFileInfo::exists(targetPath)) {
        showErrorNotice(&window, tr("字幕与配音"), tr("请先打开或添加可编辑的视频素材。"));
        return;
    }
    stop();
    HydrocapSubtitleDialog dialog(targetPath, &window);
    dialog.setObjectName(QStringLiteral("editorSubtitleDialog"));
    dialog.exec();
}

int HydrocapEditorWindow::Workspace::sourceNativeFps() const
{
    if (!original.isEmpty()) {
        const auto found = assetCache.constFind(original);
        if (found != assetCache.cend() && found->fps > 0) {
            return std::clamp(found->fps, 1, 120);
        }
    }
    for (const auto& clip : project.clips) {
        for (const auto& slice : clip.slices) {
            if (!slice.asset.image && slice.asset.fps > 0) {
                return std::clamp(slice.asset.fps, 1, 120);
            }
        }
    }
    return 30;
}

void HydrocapEditorWindow::Workspace::updatePlayhead()
{
    time->setText(clockText(timeline->position) + QStringLiteral(" / ") + clockText(project.duration()));
    updateAnimationPanel();
    const int newX = timeline->x(timeline->position);
    if (paintedPosition >= 0) {
        const int oldX = timeline->x(paintedPosition);
        const int left = std::min(oldX, newX) - 8;
        const int right = std::max(oldX, newX) + 9;
        timeline->update(QRect(left, 0, right - left, timeline->height()));
    } else {
        timeline->update(QRect(newX - 8, 0, 17, timeline->height()));
    }
    paintedPosition = timeline->position;
    if (timeline->scroll && (timer->isActive() || timeline->isScrubbing())) {
        auto* bar = timeline->scroll->horizontalScrollBar();
        const int contentLeft = bar->value() + Timeline::gutter;
        const int contentRight = bar->value() + timeline->scroll->viewport()->width() - 24;
        if (newX > contentRight) {
            bar->setValue(std::max(0, newX - timeline->scroll->viewport()->width() + 24));
        } else if (newX < contentLeft) {
            bar->setValue(std::max(0, newX - Timeline::gutter - 24));
        }
    }
}

void HydrocapEditorWindow::Workspace::showAnimationPanel()
{
    animationToggle->setChecked(true);
    updateAnimationPanel();
}

void HydrocapEditorWindow::Workspace::updateEffectInspector(const Effect* effect)
{
    inspectorTitle->setText(effect ? tr("效果属性 · %1").arg(effectName(effect->kind)) : tr("效果属性"));
    inspectorHint->setText(!effect ? tr("选中时间线上的素材或效果查看属性")
        : activeSelectedEffect() < 0 ? tr("将播放头移到效果块内，即可打点")
        : tr("在属性旁点 ◇ 打首帧；移到别处改值会自动打点"));
}

void HydrocapEditorWindow::Workspace::applyAnimatedSettings(Effect& effect, SettingsTarget target) const
{
    if (!animatedSettings || animatedSettings->target != target) return;
    for (int i = 0; i < int(Property::Count); ++i) {
        if (const auto& edited = animatedSettings->properties[i]) {
            setBaseProperty(effect, static_cast<Property>(i), edited->base);
            effect.channels[i] = edited->keys;
        }
    }
}

std::optional<Effect> HydrocapEditorWindow::Workspace::effectForPropertyEdit(SettingsTarget target) const
{
    if (target.video) return std::nullopt;
    const int index = settingsIndex(target);
    if (index < 0) return std::nullopt;
    auto effect = project.effects.at(index);
    if (settingsOwner) {
        const auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
        if (owner && owner->target == target) {
            if (const auto value = owner->pane.read(index)) effect = std::get<Effect>(*value);
        }
    }
    applyAnimatedSettings(effect, target);
    return effect;
}

void HydrocapEditorWindow::Workspace::refreshPropertyRows(SettingsView& view, bool floating)
{
    const auto effect = effectForPropertyEdit(view.target);
    const auto at = timeline->position;
    const auto local = effect ? at - effect->start : -1;
    const bool inside = effect && local >= 0 && local < effect->length;
    const auto* owner = settingsOwner ? (*settingsOwner ? &popupSettings : &sidebarSettings) : nullptr;
    const bool editable = effect && !timer->isActive() && (!owner || !*owner || (*owner)->target == view.target);
    for (const auto group : inspectorGroups) {
        auto* key = view.pane.keyButtons[int(group)];
        if (!key) continue;
        bool animated = false;
        bool exact = false;
        for (const auto property : propertyGroup(group)) {
            if (property != Property::Count && effect) {
                const auto& channel = effect->channels[int(property)];
                animated |= !channel.isEmpty();
                exact |= inside && keyAt(channel, local);
            }
        }
        for (const auto property : propertyGroup(group)) {
            if (property == Property::Count) continue;
            auto* field = view.pane.animatedFields[int(property)];
            const QSignalBlocker block(field);
            field->setEnabled(editable && (inside || (floating && !animated)));
            if (effect) {
                const auto ui = propertyUi(effect->kind, property);
                field->setValue(propertyAt(*effect, property, at) * ui.units);
            }
        }
        const auto name = effect ? propertyGroupName(effect->kind, group) : QString();
        const auto action = exact ? tr("删除当前帧的%1关键帧").arg(name)
            : animated ? tr("在当前帧添加%1关键帧").arg(name)
                       : tr("为%1设置第一个关键帧").arg(name);
        key->setEnabled(editable && inside);
        key->setChecked(animated);
        key->setText(exact ? QStringLiteral("◆") : QStringLiteral("◇"));
        key->setAccessibleName(action);
        key->setToolTip(action);
    }
}

bool HydrocapEditorWindow::Workspace::putAnimatedProperty(Effect effect, Property group, bool floating)
{
    const SettingsTarget target{false, effect.settingsId};
    const auto index = settingsIndex(target);
    if (index < 0) return false;
    if (!floating && !settingsOwner) {
        project.effects[index] = std::move(effect);
        for (auto* view : {&sidebarSettings, &popupSettings}) {
            if (*view && (*view)->target == target) (*view)->effectsVersion = project.effects;
        }
        update();
        return true;
    }
    const bool where = settingsOwner.value_or(floating);
    const auto& owner = where ? popupSettings : sidebarSettings;
    if (!owner || owner->target != target) return false;
    settingsOwner = where;
    if (!animatedSettings) animatedSettings = AnimatedSettingsDraft{target, {}};
    const auto& committed = project.effects.at(index);
    for (const auto property : propertyGroup(group)) {
        if (property != Property::Count) {
            auto& edited = animatedSettings->properties[int(property)];
            if (baseProperty(effect, property) == baseProperty(committed, property)
                && sameAnimation(effect.channels[int(property)], committed.channels[int(property)])) {
                edited.reset();
            } else {
                edited = AnimatedPropertyEdit{baseProperty(effect, property), std::move(effect.channels[int(property)])};
            }
        }
    }
    if (std::none_of(animatedSettings->properties.begin(), animatedSettings->properties.end(),
                     [](const auto& edit) { return edit.has_value(); })) {
        animatedSettings.reset();
        if (settingsValues(owner->pane) == owner->original) {
            resetSettings(where);
            return true;
        }
    }
    updateSettingsTrial();
    updateAnimationPanel();
    return true;
}

void HydrocapEditorWindow::Workspace::editNativeProperty(SettingsTarget target, bool floating,
                                                         Property property, std::optional<double> value)
{
    if (updatingSettings || timer->isActive()) return;
    auto effect = effectForPropertyEdit(target);
    if (!effect) return;
    const auto at = timeline->position;
    const auto local = at - effect->start;
    const auto group = property == Property::Y ? Property::X : property;
    const auto properties = propertyGroup(group);
    const bool animated = std::any_of(properties.begin(), properties.end(), [&](Property p) {
        return p != Property::Count && !effect->channels[int(p)].isEmpty();
    });
    if ((local < 0 || local >= effect->length) && (!floating || animated || !value)) return;
    if (value) {
        setPropertyAt(*effect, property, at, *value / propertyUi(effect->kind, property).units);
    } else {
        const bool remove = std::any_of(properties.begin(), properties.end(), [&](Property p) {
            return p != Property::Count && keyAt(effect->channels[int(p)], local);
        });
        for (const auto p : properties) {
            if (p != Property::Count) {
                if (remove) removePropertyKey(*effect, p, local);
                else editor::setValue(effect->channels[int(p)], local, propertyAt(*effect, p, at));
            }
        }
    }
    const bool usePopup = floating || (settingsWindow && settingsWindow->isVisible() && popupSettings
                                        && popupSettings->target == target);
    putAnimatedProperty(std::move(*effect), group, usePopup);
}

void HydrocapEditorWindow::Workspace::updateKeyframeLanes()
{
    if (!keyframeLane || !timeline->scroll) {
        return;
    }
    const auto index = timeline->selectedEffect;
    const bool hasEffect = index >= 0 && index < project.effects.size();
    const bool shown = hasEffect && keyframeLaneToggle->isChecked();
    keyframeLaneToggle->setEnabled(hasEffect || keyframeLaneToggle->isChecked());
    const auto gutter = Timeline::gutter + timeline->scroll->viewport()->geometry().left();
    const auto offset = timeline->scroll->horizontalScrollBar()->value();
    const auto at = timeline->position;
    QVector<editor::KeyframeLane::Row> rows;
    laneGroups.clear();
    qint64 start = 0;
    qint64 end = 0;
    const int displayed = shown ? index : -1;
    if (displayed != laneEffect) {
        laneEffect = displayed;
        keyframeLane->setData({}, 0, 0, at, timeline->pixelsPerSecond, offset, gutter);
    }
    if (shown) {
        const auto& effect = project.effects.at(index);
        start = effect.start;
        end = start + effect.length;
        for (const auto group : inspectorGroups) {
            if (!hasPropertyGroup(effect.kind, group)) {
                continue;
            }
            QVector<qint64> markers;
            for (const auto property : propertyGroup(group)) {
                if (property == Property::Count) {
                    continue;
                }
                for (const auto& key : effect.channels[int(property)]) {
                    if (key.time >= 0 && key.time < effect.length) {
                        markers.append(start + key.time);
                    }
                }
            }
            std::sort(markers.begin(), markers.end());
            markers.erase(std::unique(markers.begin(), markers.end()), markers.end());
            laneGroups.append(group);
            rows.append(editor::KeyframeLane::Row{propertyGroupName(effect.kind, group), std::move(markers)});
        }
    }
    keyframeLane->setData(std::move(rows), start, end, at, timeline->pixelsPerSecond, offset, gutter);
    keyframeLane->setVisible(shown);
    const int height = shown ? keyframeLane->height() : 0;
    if (timeline->keyframeLaneHeight != height) {
        timeline->keyframeLaneHeight = height;
        timeline->updateGeometryForDuration();
    }
}

bool HydrocapEditorWindow::Workspace::moveLaneKey(int row, qint64 from, qint64 to)
{
    if (laneEffect < 0 || laneEffect != timeline->selectedEffect || laneEffect >= project.effects.size()
        || row < 0 || row >= laneGroups.size() || settingsPreview) {
        return false;
    }
    auto effect = project.effects.at(laneEffect);
    const auto old = from - effect.start;
    const auto target = to - effect.start;
    if (old == target || target < 0 || target >= effect.length) {
        return false;
    }
    const auto properties = propertyGroup(laneGroups.at(row));
    for (const auto property : properties) {
        if (property != Property::Count && keyAt(effect.channels[int(property)], target)) {
            status->setText(tr("该位置已有同属性的关键帧"));
            return false;
        }
    }
    bool moved = false;
    for (const auto property : properties) {
        if (property == Property::Count) {
            continue;
        }
        auto& keys = effect.channels[int(property)];
        const auto found = editor::findKey(keys, old);
        if (found != keys.cend() && found->time == old) {
            auto key = *found;
            keys.removeAt(found - keys.cbegin());
            key.time = target;
            editor::putKey(keys, key);
            moved = true;
        }
    }
    if (moved) {
        project.effects[laneEffect] = std::move(effect);
        status->clear();
        update();
    }
    return moved;
}

void HydrocapEditorWindow::Workspace::removeLaneKey(int row, qint64 at)
{
    if (laneEffect < 0 || laneEffect != timeline->selectedEffect || laneEffect >= project.effects.size()
        || row < 0 || row >= laneGroups.size() || settingsPreview) {
        return;
    }
    auto& effect = project.effects[laneEffect];
    for (const auto property : propertyGroup(laneGroups.at(row))) {
        if (property != Property::Count) {
            removePropertyKey(effect, property, at - effect.start);
        }
    }
    update();
}

void HydrocapEditorWindow::Workspace::updateAnimationPanel()
{
    const int index = timeline->selectedEffect;
    const Effect* effect = index >= 0 && index < project.effects.size() ? &project.effects.at(index) : nullptr;
    updateEffectInspector(effect);
    updateSettingsSidebar();
    if (sidebarSettings) refreshPropertyRows(*sidebarSettings, false);
    if (popupSettings) refreshPropertyRows(*popupSettings, true);
    updateKeyframeLanes();
    const bool shown = animationToggle->isChecked();
    animationToggle->setEnabled(effect || shown);
    if (!shown) {
        return;
    }
    if (!effect) {
        animationTitle->setText(tr("请选中一个效果块"));
        animationPanel->setEnabled(false);
        curveView->setData({}, 0, -1, 0, propertyUi(EffectKind::Zoom, Property::X));
        return;
    }
    animationPanel->setEnabled(true);
    const auto local = timeline->position - effect->start;
    const bool inside = local >= 0 && local < effect->length;
    animationTitle->setText(inside ? effectName(effect->kind) : tr("将播放头移入效果块"));
    if (animationKind != int(effect->kind)) {
        const QSignalBlocker block(animationProperty);
        const auto last = animationProperty->currentData();
        animationProperty->clear();
        const auto add = [&](Property p) {
            animationProperty->addItem(propertyUi(effect->kind, p).name, int(p));
        };
        if (isCameraEffect(effect->kind) || effect->kind == EffectKind::Label) {
            add(Property::Scale);
        }
        add(Property::X);
        add(Property::Y);
        if (hasRadius(effect->kind)) {
            add(Property::Radius);
        }
        if (!isCameraEffect(effect->kind) && effect->kind != EffectKind::Mosaic) {
            add(Property::Opacity);
        }
        const auto choice = last.isValid() ? animationProperty->findData(last) : -1;
        animationProperty->setCurrentIndex(std::max(0, choice));
        animationKind = int(effect->kind);
    }
    const auto property = static_cast<Property>(animationProperty->currentData().toInt());
    const auto ui = propertyUi(effect->kind, property);
    const auto& keys = effect->channels[int(property)];
    const auto key = editor::findKey(keys, local);
    const bool exact = inside && key != keys.cend() && key->time == local;
    const bool editable = inside && !timer->isActive();
    const bool outgoing = exact && key + 1 != keys.cend() && (key + 1)->time < effect->length;
    {
        const QSignalBlocker block(animationValue);
        animationValue->setRange(ui.min * ui.units, ui.max * ui.units);
        animationValue->setSuffix(ui.suffix);
        animationValue->setSingleStep(ui.units == 1 ? 0.1 : 1);
        animationValue->setValue(propertyAt(*effect, property, timeline->position) * ui.units);
        animationValue->setEnabled(editable);
    }
    animationCurve->setEnabled(editable && outgoing);
    animationCurve->setCurrentIndex(outgoing ? int(key->curve) : -1);
    addKey->setText(exact ? tr("◆ 删关键帧") : tr("◇ 设关键帧"));
    addKey->setEnabled(editable);
    const auto before = editor::findKey(keys, std::min(effect->length, local));
    previousKey->setEnabled(before != keys.cbegin() && (before - 1)->time >= 0);
    const auto after = editor::findKey(keys, std::max<qint64>(0, local + 1));
    nextKey->setEnabled(after != keys.cend() && after->time >= 0 && after->time < effect->length);
    curveView->setData(keys, effect->length, local, baseProperty(*effect, property), ui);
}

void HydrocapEditorWindow::Workspace::jumpAnimationKey(bool next)
{
    const int index = timeline->selectedEffect;
    if (index < 0 || index >= project.effects.size() || animationProperty->currentIndex() < 0) {
        return;
    }
    const auto& effect = project.effects.at(index);
    const auto& keys = effect.channels[animationProperty->currentData().toInt()];
    const auto local = timeline->position - effect.start;
    auto key = editor::findKey(keys, next ? std::max<qint64>(0, local + 1)
                                         : std::min(effect.length, local));
    if (!next) {
        if (key == keys.cbegin()) {
            return;
        }
        --key;
    }
    if (key != keys.cend() && key->time >= 0 && key->time < effect.length) {
        stop();
        seek(effect.start + key->time);
    }
}

void HydrocapEditorWindow::Workspace::toggleAnimationKey()
{
    const int index = activeSelectedEffect();
    if (index < 0 || animationProperty->currentIndex() < 0 || timer->isActive()) {
        return;
    }
    auto& effect = project.effects[index];
    const auto p = static_cast<Property>(animationProperty->currentData().toInt());
    auto& keys = effect.channels[int(p)];
    const auto local = timeline->position - effect.start;
    const auto key = editor::findKey(keys, local);
    if (key != keys.cend() && key->time == local) {
        const auto slot = key - keys.cbegin();
        const auto value = key->value;
        keys.removeAt(slot);
        if (keys.isEmpty()) {
            setBaseProperty(effect, p, value);
        }
    } else {
        editor::setValue(keys, local, propertyAt(effect, p, timeline->position));
    }
    update();
}

void HydrocapEditorWindow::Workspace::consumePreviewFrame()
{
    if ((!window.isVisible() && !settingsPreview) || !proxySource.isEmpty()) {
        return;
    }

    bool newImage = false;
    if (!current.slice.asset.image && !current.slice.asset.path.isEmpty() && frameConverter) {
        QImage image;
        std::uint64_t readyRev = displayedRevision;
        if (frameConverter->takeLatest(displayedRevision, image, readyRev)) {
            displayedRevision = readyRev;
            lastFrame = std::move(image);
            newImage = true;
            if (priming) {
                stopPrime(true);
            }
        }
    }

    const auto& rendering = previewProject();
    const auto position = previewPosition();
    const bool effectTimeChanged = !rendering.effects.isEmpty() && renderedPosition != position;
    const bool blankWithEffects = lastFrame.isNull() && current.slice.length <= 0
        && effectActiveAt(rendering, position);
    const bool gapTimeChanged = lastFrame.isNull() && current.slice.length <= 0
        && renderedPosition != position;
    if (newImage || gapTimeChanged || ((!lastFrame.isNull() || blankWithEffects)
                     && (previewSize != preview->size() || effectTimeChanged))) {
        refreshPreview();
    }
}

void HydrocapEditorWindow::Workspace::refreshPreview()
{
    if (!proxySource.isEmpty()) {
        preview->setHandles({});
        return;
    }
    const auto& rendering = previewProject();
    const auto position = previewPosition();
    const auto showFrame = [&](const QImage& frame, const QSize& size) {
        const auto pixmap = QPixmap::fromImage(renderFrame(frame, rendering, position, size));
        preview->setPixmap(pixmap);
        renderedPosition = position;
        updatePreviewHandles();
    };
    if (lastFrame.isNull()) {
        preview->setHandles({});
        const qint64 probe = std::min(position, rendering.duration() - 1);
        if (rendering.clips.isEmpty()) {
            preview->setText(tr("将素材拖到轨道开始剪辑"));
        } else if (probe < 0 || previewHit(rendering, position).slice.length == 0) {
            if (!effectActiveAt(rendering, position)) {
                preview->setText(tr("空白区间"));
                return;
            }
            previewSize = preview->size();
            const QSize size = canvasSize().scaled(previewSize, Qt::KeepAspectRatio);
            if (size.isEmpty()) {
                return;
            }
            QImage black(size, QImage::Format_RGB32);
            black.fill(Qt::black);
            showFrame(black, size);
            return;
        } else {
            preview->setText(tr("正在等待视频帧…"));
        }
        return;
    }
    preview->setHandles({});
    previewSize = preview->size();
    const QSize size = canvasSize().scaled(previewSize, Qt::KeepAspectRatio);
    if (!size.isEmpty()) {
        showFrame(lastFrame, size);
    }
}

int HydrocapEditorWindow::Workspace::activeSelectedEffect() const
{
    const int index = timeline->selectedEffect;
    if (index < 0 || index >= project.effects.size()) {
        return -1;
    }
    const auto& effect = project.effects.at(index);
    if (timeline->position < effect.start || timeline->position >= effect.start + effect.length) {
        return -1;
    }
    return index;
}

QRectF HydrocapEditorWindow::Workspace::previewSourceRect() const
{
    const auto size = preview->pixmap().size();
    if (lastFrame.isNull() || size.isEmpty()) {
        return QRectF(0, 0, 1, 1);
    }
    const auto fitted = lastFrame.size().scaled(size, Qt::KeepAspectRatio);
    const double width = fitted.width() / double(size.width());
    const double height = fitted.height() / double(size.height());
    return QRectF((1 - width) / 2, (1 - height) / 2, width, height);
}

void HydrocapEditorWindow::Workspace::updatePreviewHandles()
{
    QVector<PreviewHandle> handles;
    QRectF frameGuide;
    QRectF trackingGuide;
    const int index = activeSelectedEffect();
    const auto target = settingsTarget(false, index);
    const auto* owner = settingsOwner ? (*settingsOwner ? &popupSettings : &sidebarSettings) : nullptr;
    const bool blocked = (owner && *owner && (*owner)->target != target) || previewPosition() != timeline->position;
    const auto candidate = !blocked && target.id ? effectForPropertyEdit(target) : std::nullopt;
    if (candidate && timeline->position >= candidate->start && timeline->position < candidate->start + candidate->length
        && !preview->pixmap().isNull()) {
        const auto& effect = *candidate;
        const auto rect = previewSourceRect();
        const auto& rendering = previewProject();
        const auto view = cameraView(rendering, timeline->position);
        const bool camera = isCameraEffect(effect.kind);
        const auto pose = camera ? EffectPose{} : effectPose(rendering, effect, timeline->position);
        const auto point = camera ? QPointF(0.5, 0.5) : view.map(pose.center);
        const QPointF center(rect.left() + point.x() * rect.width(), rect.top() + point.y() * rect.height());
        handles.append({center, 0});
        if (camera && effect.cameraGuides) {
            frameGuide = rect;
            if (trackingEnabled(effect)) {
                const auto framing = effect.camera.framing;
                const auto radius = effect.camera.sensitivity;
                trackingGuide = QRectF(rect.left() + (framing.x() - radius) * rect.width(),
                                       rect.top() + (framing.y() - radius) * rect.height(),
                                       2 * radius * rect.width(), 2 * radius * rect.height()).intersected(rect);
            }
        }
        if (hasRadius(effect.kind)) {
            const QSize canvas = preview->pixmap().size();
            const double aspect = canvas.height() > 0 ? double(canvas.width()) / canvas.height()
                                                        : 16.0 / 9.0;
            const double radius = std::max(8.0 / std::max(1, canvas.height()), pose.radius);
            const double side = center.x() + radius / aspect <= 1.0 ? 1.0 : -1.0;
            handles.append({center + QPointF(side * radius / aspect, 0), 1});
        }
    }
    preview->setHandles(handles);
    preview->setCameraGuides(frameGuide, trackingGuide);
}

void HydrocapEditorWindow::Workspace::beginPreviewEdit(int kind, const QPointF& point)
{
    const int index = activeSelectedEffect();
    if (index < 0) {
        return;
    }
    if (timer->isActive()) {
        stop();
    }
    const auto target = settingsTarget(false, index);
    const auto candidate = effectForPropertyEdit(target);
    if (!candidate || previewPosition() != timeline->position) return;
    const auto& effect = *candidate;
    previewDragEffect = index;
    previewDragKind = kind;
    const auto at = timeline->position;
    const bool camera = isCameraEffect(effect.kind);
    const auto& rendering = previewProject();
    const auto pose = camera ? EffectPose{} : effectPose(rendering, effect, at);
    const auto rect = previewSourceRect();
    const QPointF normalized((point.x() - rect.left()) / std::max(0.001, rect.width()),
                             (point.y() - rect.top()) / std::max(0.001, rect.height()));
    const auto view = cameraView(rendering, at);
    previewPressPoint = camera ? normalized : view.unmap(normalized);
    previewDragScale = view.zoom;
    previewDragOffset = {propertyAt(effect, Property::X, at), propertyAt(effect, Property::Y, at)};
    previewDragRadius = propertyAt(effect, Property::Radius, at);
    previewDragWeight = camera ? 1 : std::max(0.05, pose.inputWeight);
    if (kind == 1) {
        const auto center = view.map(pose.center);
        const auto size = preview->pixmap().size();
        previewDragDistance = std::hypot((normalized.x() - center.x()) * rect.width()
                                           * size.width() / std::max(1, size.height()),
                                         (normalized.y() - center.y()) * rect.height());
    }
    status->setText(camera ? tr("拖动画面调整摄像机取景")
                           : kind == 1 ? tr("拖动调整作用范围") : tr("在预览上拖动调整效果位置"));
}

void HydrocapEditorWindow::Workspace::movePreviewEdit(const QPointF& point)
{
    if (previewDragEffect < 0 || previewDragEffect >= project.effects.size()) {
        return;
    }
    const auto target = settingsTarget(false, previewDragEffect);
    auto candidate = effectForPropertyEdit(target);
    if (!candidate) return;
    auto& effect = *candidate;
    const auto at = timeline->position;
    const auto rect = previewSourceRect();
    const QPointF normalized((point.x() - rect.left()) / std::max(0.001, rect.width()),
                             (point.y() - rect.top()) / std::max(0.001, rect.height()));
    const bool camera = isCameraEffect(effect.kind);
    const auto& rendering = previewProject();
    const auto view = cameraView(rendering, at);
    if (previewDragKind == 1 && hasRadius(effect.kind)) {
        const auto center = view.map(effectPose(rendering, effect, at).center);
        const auto size = preview->pixmap().size();
        const double distance = std::hypot((normalized.x() - center.x()) * rect.width()
                                              * size.width() / std::max(1, size.height()),
                                            (normalized.y() - center.y()) * rect.height());
        setPropertyAt(effect, Property::Radius, at,
                      previewDragRadius + (distance - previewDragDistance) / previewDragWeight);
    } else {
        const QPointF delta = camera ? (previewPressPoint - normalized) / std::max(.01, previewDragScale)
            : (view.unmap(normalized) - previewPressPoint) / previewDragWeight;
        setPositionAt(effect, at, previewDragOffset + delta);
    }
    const bool floating = settingsWindow && settingsWindow->isVisible() && popupSettings
        && popupSettings->target == target;
    putAnimatedProperty(std::move(effect), previewDragKind == 1 ? Property::Radius : Property::X, floating);
}

void HydrocapEditorWindow::Workspace::endPreviewEdit()
{
    const int finished = previewDragEffect;
    previewDragEffect = -1;
    previewDragKind = 0;
    if (finished >= 0 && finished < project.effects.size()) {
        timeline->resetHover();
        update();
    }
    status->clear();
}

void HydrocapEditorWindow::Workspace::adjustPreview(int steps)
{
    const int index = activeSelectedEffect();
    if (index < 0) {
        return;
    }
    if (timer->isActive()) {
        stop();
    }
    const auto target = settingsTarget(false, index);
    auto candidate = effectForPropertyEdit(target);
    if (!candidate || previewPosition() != timeline->position) return;
    auto& effect = *candidate;
    Property changed = Property::Count;
    const auto at = timeline->position;
    if (isCameraEffect(effect.kind) || effect.kind == EffectKind::Label) {
        setPropertyAt(effect, Property::Scale, at, propertyAt(effect, Property::Scale, at) + steps * 0.1);
        changed = Property::Scale;
    } else if (hasRadius(effect.kind)) {
        setPropertyAt(effect, Property::Radius, at, propertyAt(effect, Property::Radius, at) + steps * 0.01);
        changed = Property::Radius;
    }
    if (changed != Property::Count) {
        const bool floating = settingsWindow && settingsWindow->isVisible() && popupSettings
            && popupSettings->target == target;
        putAnimatedProperty(std::move(effect), changed, floating);
    }
}

bool HydrocapEditorWindow::Workspace::insertEffect(EffectKind kind, qint64 position, int track)
{
    if (project.duration() < 100) {
        showErrorNotice(&window, tr("剪辑提示"), tr("请先添加视频素材。"));
        return false;
    }
    qint64 start = std::clamp(position, qint64(0), project.duration() - 100);
    if (kind != EffectKind::Key && kind != EffectKind::Camera) {
        const auto hit = project.at(start);
        qint64 distance = clickSnapDistance(timeline->pixelsPerSecond);
        qint64 snapped = start;
        for (const auto& click : hit.slice.asset.clicks) {
            const qint64 candidate = hit.timelineStart + click.time - hit.slice.in;
            if (candidate >= hit.timelineStart && candidate < hit.timelineStart + hit.slice.length
                && std::abs(candidate - start) < distance) {
                distance = std::abs(candidate - start);
                snapped = candidate;
            }
        }
        start = std::min(snapped, project.duration() - 100);
    }
    Effect effect = makeEffect(kind, start, std::min<qint64>(1000, project.duration() - start));
    if (effect.length < 100) {
        showErrorNotice(&window, tr("剪辑提示"), tr("当前位置无法放置该效果。"));
        return false;
    }
    int chosen = -1;
    if (track >= 0 && track < project.tracks.size()) {
        effect.track = track;
        if (project.canPlace(effect)) {
            chosen = track;
        }
    }
    if (chosen < 0) {
        for (int t = 0; t < project.tracks.size(); ++t) {
            effect.track = t;
            if (project.canPlace(effect)) {
                chosen = t;
                break;
            }
        }
    }
    if (chosen < 0) {
        int number = int(project.tracks.size()) + 1;
        QString name;
        do {
            name = tr("效果 %1").arg(number++);
        } while (project.tracks.contains(name));
        project.tracks.append(name);
        chosen = int(project.tracks.size()) - 1;
        effect.track = chosen;
        if (!project.canPlace(effect)) {
            project.tracks.removeLast();
            showErrorNotice(&window, tr("剪辑提示"), tr("此位置与同轨道的效果重叠。请选择空位或另一条轨道。"));
            return false;
        }
    }
    effect.track = chosen;
    status->clear();
    timeline->activeTrack = chosen;
    effect.settingsId = newSettingsId();
    project.effects.append(effect);
    timeline->selectedEffect = int(project.effects.size()) - 1;
    timeline->selectedClips.clear();
    timeline->resetHover();
    update();
    return true;
}

bool HydrocapEditorWindow::Workspace::insertDroppedEffects(const QVector<Effect>& planned)
{
    if (planned.isEmpty()) {
        return false;
    }
    int neededTracks = int(project.tracks.size());
    int chosenTrack = -1;
    QVector<Effect> accepted;
    accepted.reserve(planned.size());
    for (const auto& item : planned) {
        Effect effect = item;
        if (!validEffectKind(int(effect.kind))
            || effect.track < 0 || effect.start < 0 || effect.length < 100
            || effect.start + effect.length > project.duration()) {
            showErrorNotice(&window, tr("剪辑提示"), tr("当前位置无法放置该效果。"));
            return false;
        }
        if (effect.track < project.tracks.size() && !project.canPlace(effect)) {
            showErrorNotice(&window, tr("剪辑提示"), tr("此位置与同轨道的效果重叠。请选择空位或另一条轨道。"));
            return false;
        }
        for (const auto& other : accepted) {
            if (other.track == effect.track
                && effect.start < other.start + other.length
                && other.start < effect.start + effect.length) {
                showErrorNotice(&window, tr("剪辑提示"), tr("放置位置冲突，请重试。"));
                return false;
            }
        }
        neededTracks = std::max(neededTracks, effect.track + 1);
        chosenTrack = effect.track;
        accepted.append(effect);
    }
    while (project.tracks.size() < neededTracks) {
        int number = int(project.tracks.size()) + 1;
        QString name;
        do {
            name = tr("效果 %1").arg(number++);
        } while (project.tracks.contains(name));
        project.tracks.append(name);
    }
    const auto autoRun = project.nextAutoRun++;
    for (auto& effect : accepted) {
        if (effect.autoTarget) {
            effect.autoRun = autoRun;
        }
        effect.settingsId = newSettingsId();
        project.effects.append(effect);
    }
    status->clear();
    timeline->activeTrack = chosenTrack;
    timeline->selectedEffect = int(project.effects.size()) - 1;
    timeline->selectedClips.clear();
    timeline->resetHover();
    update();
    return true;
}

void HydrocapEditorWindow::Workspace::configureDroppedItem(const Timeline::DropRequest& request)
{
    const QString dialogName = QStringLiteral("editorConfigureDrop");
    if (window.findChild<QDialog*>(dialogName) || !timeline->planDrop(request, {}).visible) {
        return;
    }
    if (!closeSettings() || !timeline->planDrop(request, {}).visible) return;
    stop();
    const bool media = request.kind < 0;
    const auto kind = static_cast<EffectKind>(request.kind);
    const bool autoAvailable = request.clipIndex >= 0
        && (kind == EffectKind::Zoom || kind == EffectKind::Circle || kind == EffectKind::Mosaic
            || kind == EffectKind::Flash || kind == EffectKind::Key);
    QDialog dialog(&window);
    dialog.setObjectName(dialogName);
    dialog.setWindowTitle(media ? tr("放置素材") : tr("放置效果"));
    auto* form = new QFormLayout(&dialog);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    auto* title = new QLabel(media ? QFileInfo(request.path).fileName() : effectName(kind), &dialog);
    title->setTextFormat(Qt::PlainText);
    title->setWordWrap(true);
    form->addRow(title);
    auto* track = new QComboBox(&dialog);
    track->setObjectName(QStringLiteral("editorDropTrack"));
    const auto& tracks = media ? project.videoTracks : project.tracks;
    for (int i = 0; i < tracks.size(); ++i) {
        track->addItem(tracks.at(i), i);
    }
    track->setCurrentIndex(std::clamp(request.preferredTrack, 0, int(tracks.size()) - 1));
    form->addRow(media ? tr("视频轨道") : tr("首选效果轨道"), track);

    QList<QDoubleSpinBox*> numbers;
    QList<QSpinBox*> integers;
    const auto number = [&](const char* name, const QString& label, double lower, double upper,
                            double value, const QString& suffix, int decimals = 3) {
        auto* field = new QDoubleSpinBox(&dialog);
        field->setObjectName(QString::fromLatin1(name));
        field->setDecimals(decimals);
        field->setRange(lower, upper);
        field->setValue(value);
        field->setSuffix(suffix);
        field->setSingleStep(.1);
        form->addRow(label, field);
        numbers.append(field);
        return field;
    };
    const auto milliseconds = [&](const char* name, const QString& label, int value, int maximum) {
        auto* field = new QSpinBox(&dialog);
        field->setObjectName(QString::fromLatin1(name));
        field->setRange(0, maximum);
        field->setSuffix(tr(" 毫秒"));
        field->setValue(value);
        form->addRow(label, field);
        integers.append(field);
        return field;
    };
    QDoubleSpinBox* sourceStart = nullptr;
    QDoubleSpinBox* sourceEnd = nullptr;
    QDoubleSpinBox* length = nullptr;
    QComboBox* generation = nullptr;
    QDoubleSpinBox* scale = nullptr;
    QSpinBox* lead = nullptr;
    QSpinBox* hold = nullptr;
    QSpinBox* release = nullptr;
    QSpinBox* gap = nullptr;
    QDoubleSpinBox* radius = nullptr;
    QCheckBox* connect = nullptr;
    if (media) {
        const double duration = request.mediaLength / 1000.0;
        sourceStart = number("editorDropSourceStart", tr("保留素材起点"), 0, duration, 0, tr(" 秒"));
        sourceEnd = number("editorDropSourceEnd", tr("保留素材终点"), 0, duration, duration, tr(" 秒"));
    } else {
        if (autoAvailable) {
            generation = new QComboBox(&dialog);
            generation->setObjectName(QStringLiteral("editorDropGeneration"));
            generation->addItem(tr("按录制事件自动生成"));
            generation->addItem(tr("在放置位置生成单个效果"));
            form->addRow(tr("生成方式"), generation);
        }
        const double maxDuration = project.duration() / 1000.0;
        length = number("editorDropEffectDuration", tr("单个效果时长"), .1, maxDuration,
                        std::min(1.0, maxDuration), tr(" 秒"));
        if (kind == EffectKind::Zoom) {
            const auto& defaults = project.autoZoom;
            scale = number("editorDropZoomScale", tr("放大倍率"), 1, 10, defaults.zoom,
                           QStringLiteral(" ×"), 2);
            lead = milliseconds("editorDropZoomLead", tr("推近用时"), defaults.leadMs, 1800);
            release = milliseconds("editorDropZoomReturn", tr("退回全景用时"), defaults.returnMs, 1800);
            if (autoAvailable) {
                hold = milliseconds("editorDropZoomHold", tr("点击后保留取景"), defaults.holdMs, 4000);
                gap = milliseconds("editorDropZoomMergeInterval", tr("同一区域合并间隔"), defaults.mergeMs, 1800);
                radius = number("editorDropZoomMergeDistance", tr("同一区域合并距离"), 0, 40,
                                defaults.mergeRadius * 100, QStringLiteral(" %"), 1);
                connect = new QCheckBox(tr("相邻放大保持同一条运镜轨迹"), &dialog);
                connect->setObjectName(QStringLiteral("editorDropZoomConnect"));
                connect->setChecked(defaults.connect);
                form->addRow(tr("镜头衔接"), connect);
            }
        }
    }
    auto* summary = new QLabel(&dialog);
    summary->setObjectName(QStringLiteral("editorDropPreview"));
    summary->setTextFormat(Qt::PlainText);
    summary->setWordWrap(true);
    form->addRow(tr("放置预览"), summary);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    const auto retained = [&] {
        return std::pair{qRound64(sourceStart->value() * 1000), qRound64(sourceEnd->value() * 1000)};
    };
    const auto plan = [&] {
        Timeline::DropOptions options;
        options.track = track->currentData().toInt();
        if (media) {
            const auto [in, out] = retained();
            if (out <= in) {
                return Timeline::DropPreview{};
            }
            options.mediaLength = out - in;
        } else {
            options.automatic = generation && generation->currentIndex() == 0;
            if (!options.automatic) {
                options.effectLength = qRound64(length->value() * 1000);
            }
            if (scale) {
                auto settings = project.autoZoom;
                settings.zoom = scale->value();
                settings.leadMs = lead->value();
                settings.returnMs = release->value();
                if (hold) {
                    settings.holdMs = hold->value();
                    settings.mergeMs = gap->value();
                    settings.mergeRadius = radius->value() / 100;
                    settings.connect = connect->isChecked();
                }
                options.zoom = settings;
            }
        }
        return timeline->planDrop(request, options);
    };
    const auto refresh = [&] {
        const bool automatic = generation && generation->currentIndex() == 0;
        if (length) {
            length->setEnabled(!automatic);
        }
        if (hold) {
            hold->setEnabled(automatic);
            gap->setEnabled(automatic);
            radius->setEnabled(automatic);
            connect->setEnabled(automatic);
        }
        auto planned = plan();
        buttons->button(QDialogButtonBox::Ok)->setEnabled(planned.visible);
        if (planned.visible) {
            qint64 end = planned.start + planned.length;
            for (const auto& effect : planned.effects) {
                end = std::max(end, effect.start + effect.length);
            }
            const QString trackName = planned.track < tracks.size()
                ? tracks.at(planned.track) : tr("新建效果轨道");
            summary->setText(tr("%1 个片段 · %2 · %3–%4 秒")
                .arg(media ? 1 : planned.effects.size()).arg(trackName)
                .arg(seconds(planned.start)).arg(seconds(end)));
        } else {
            summary->setText(media && retained().second <= retained().first
                ? tr("保留终点必须晚于起点。") : tr("此位置无法放置，请调整参数或轨道。"));
        }
        timeline->showConfigureDropPreview(std::move(planned));
    };
    QObject::connect(track, &QComboBox::currentIndexChanged, &dialog, refresh);
    if (generation) QObject::connect(generation, &QComboBox::currentIndexChanged, &dialog, refresh);
    if (connect) QObject::connect(connect, &QCheckBox::toggled, &dialog, refresh);
    for (auto* field : numbers) QObject::connect(field, &QDoubleSpinBox::valueChanged, &dialog, refresh);
    for (auto* field : integers) QObject::connect(field, &QSpinBox::valueChanged, &dialog, refresh);
    refresh();
    const bool accepted = dialog.exec() == QDialog::Accepted;
    timeline->showConfigureDropPreview({});
    if (!accepted) {
        return;
    }
    const auto planned = plan();
    if (!planned.visible) {
        return;
    }
    if (media) {
        appendAsset(request.path, planned.start, planned.track, retained());
    } else {
        insertDroppedEffects(planned.effects);
    }
}

void HydrocapEditorWindow::Workspace::editAutoZoomDefaults()
{
    stop();
    QDialog dialog(&window);
    dialog.setWindowTitle(tr("自动放大生成设置"));
    auto* form = new QFormLayout(&dialog);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    auto* note = new QLabel(tr("仅影响本草稿中接下来拖到视频上的放大，不会改动已生成的效果块。"), &dialog);
    note->setWordWrap(true);
    form->addRow(note);
    const auto& currentOptions = project.autoZoom;
    const auto ms = [&](const QString& name, int value, int maximum) {
        auto* field = new QSpinBox(&dialog);
        field->setRange(0, maximum);
        field->setSuffix(tr(" 毫秒"));
        field->setValue(value);
        form->addRow(name, field);
        return field;
    };
    auto* scale = new QDoubleSpinBox(&dialog);
    scale->setRange(1, 10);
    scale->setDecimals(2);
    scale->setSingleStep(.1);
    scale->setSuffix(QStringLiteral(" ×"));
    scale->setValue(currentOptions.zoom);
    form->addRow(tr("默认倍率"), scale);
    auto* lead = ms(tr("点击前提前推近"), currentOptions.leadMs, 1800);
    auto* hold = ms(tr("点击后保留取景"), currentOptions.holdMs, 4000);
    auto* release = ms(tr("退回全景用时"), currentOptions.returnMs, 1800);
    auto* gap = ms(tr("同一区域合并间隔"), currentOptions.mergeMs, 1800);
    auto* radius = new QDoubleSpinBox(&dialog);
    radius->setRange(0, 40);
    radius->setDecimals(1);
    radius->setSuffix(QStringLiteral(" %"));
    radius->setValue(currentOptions.mergeRadius * 100);
    radius->setToolTip(tr("按原素材的宽高比例衡量两个点击点的距离。设为 0 时不按距离合并不同位置。"));
    form->addRow(tr("同一区域合并距离"), radius);
    auto* connect = new QCheckBox(tr("相邻放大保持同一条运镜轨迹"), &dialog);
    connect->setChecked(currentOptions.connect);
    form->addRow(tr("镜头衔接"), connect);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() == QDialog::Accepted) {
        project.autoZoom = {scale->value(), lead->value(), hold->value(), release->value(),
                           gap->value(), radius->value() / 100, connect->isChecked()};
    }
}

SettingsPane HydrocapEditorWindow::Workspace::makeEffectSettings(int index, QWidget* parent)
{
    const auto& effect = project.effects.at(index);
    SettingsPane pane;
    auto* root = pane.widget = new QWidget(parent);
    auto* layout = new QVBoxLayout(root);
    auto* scroll = new QScrollArea(root);
    scroll->setObjectName(QStringLiteral("editorEffectSettingsScroll"));
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* body = new QWidget(scroll);
    auto* main = new QFormLayout(body);
    main->setRowWrapPolicy(QFormLayout::WrapLongRows);
    main->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    scroll->setWidget(body);
    layout->addWidget(scroll, 1);
    auto* form = main;
    const auto number = [root, &form, &pane](const QString& title, double min, double max, double value,
                                             const QString& suffix = QString()) {
        auto* field = new QDoubleSpinBox(root);
        field->setDecimals(3);
        field->setRange(min, max);
        field->setValue(value);
        field->setSuffix(suffix);
        form->addRow(title, field);
        pane.controls.append(field);
        return field;
    };
    const auto animatedRow = [&, root](Property group) {
        const std::array<const char*, int(Property::Count)> names{
            "editorEffectPositionX", "editorEffectPositionY", "editorEffectScale",
            "editorEffectRadius", "editorEffectOpacity"};
        const std::array<const char*, int(Property::Count)> keys{
            "editorEffectPositionKey", "", "editorEffectScaleKey", "editorEffectRadiusKey", "editorEffectOpacityKey"};
        auto* row = new QWidget(root);
        auto* fields = new QHBoxLayout(row);
        fields->setContentsMargins(0, 0, 0, 0);
        fields->setSpacing(4);
        for (const auto property : propertyGroup(group)) {
            if (property == Property::Count) continue;
            const auto ui = propertyUi(effect.kind, property);
            auto* field = new QDoubleSpinBox(row);
            field->setObjectName(group == Property::Scale && isCameraEffect(effect.kind)
                ? QStringLiteral("editorCameraZoom") : QString::fromLatin1(names[int(property)]));
            field->setAccessibleName(ui.name);
            field->setDecimals(2);
            field->setRange(ui.min * ui.units, ui.max * ui.units);
            field->setSingleStep(ui.units == 1 ? .1 : 1);
            field->setPrefix(property == Property::X ? QStringLiteral("X ")
                             : property == Property::Y ? QStringLiteral("Y ") : QString());
            field->setSuffix(ui.suffix);
            field->setValue(propertyAt(effect, property, timeline->position) * ui.units);
            field->setKeyboardTracking(false);
            field->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            pane.animatedFields[int(property)] = field;
            fields->addWidget(field, 1);
        }
        auto* key = new QToolButton(row);
        key->setObjectName(QString::fromLatin1(keys[int(group)]));
        key->setText(QStringLiteral("◇"));
        key->setCheckable(true);
        key->setFixedWidth(27);
        pane.keyButtons[int(group)] = key;
        fields->addWidget(key);
        form->addRow(propertyGroupName(effect.kind, group), row);
    };
    auto* begin = number(tr("开始位置"), 0, std::max(0.0, (project.duration()-100)/1000.0),
                         effect.start / 1000.0, tr(" 秒"));
    auto* length = number(tr("时长"), .1, project.duration() / 1000.0,
                          effect.length / 1000.0, tr(" 秒"));
    auto* track = new HydrocapComboBox(root);
    track->addItems(project.tracks);
    track->setCurrentIndex(effect.track);
    form->addRow(tr("轨道"), track);
    pane.controls.append(track);
    QDoubleSpinBox* block = nullptr;
    QDoubleSpinBox* animation = nullptr;
    QComboBox* curve = nullptr;
    QLineEdit* label = nullptr;
    QCheckBox* follow = nullptr;
    QCheckBox* enterAnimation = nullptr;
    QCheckBox* exitAnimation = nullptr;
    QCheckBox* connectAuto = nullptr;
    QCheckBox* constrain = nullptr;
    QCheckBox* guides = nullptr;
    QDoubleSpinBox* panDuration = nullptr;
    QDoubleSpinBox* sensitivity = nullptr;
    QDoubleSpinBox* edge = nullptr;
    QDoubleSpinBox* edgeResponse = nullptr;
    QDoubleSpinBox* confirm = nullptr;
    QDoubleSpinBox* framingX = nullptr;
    QDoubleSpinBox* framingY = nullptr;
    QDoubleSpinBox* exitDuration = nullptr;
    QComboBox* motionCurve = nullptr;
    const bool camera = isCameraEffect(effect.kind);
    const auto fold = [root](QFormLayout* outer, const QString& title, const QString& name) {
        auto* toggle = new QToolButton(root);
        toggle->setObjectName(name);
        toggle->setText(title);
        toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        toggle->setArrowType(Qt::RightArrow);
        toggle->setCheckable(true);
        auto* contents = new QWidget(root);
        auto* nested = new QFormLayout(contents);
        nested->setContentsMargins(12, 0, 0, 0);
        nested->setRowWrapPolicy(QFormLayout::WrapLongRows);
        nested->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        outer->addRow(toggle);
        outer->addRow(contents);
        contents->hide();
        QObject::connect(toggle, &QToolButton::toggled, contents, [toggle, contents](bool expanded) {
            toggle->setArrowType(expanded ? Qt::DownArrow : Qt::RightArrow);
            contents->setVisible(expanded);
        });
        return nested;
    };
    if (camera) {
        animatedRow(Property::Scale);
    }
    if (effect.kind == EffectKind::Zoom) {
        form = fold(main, tr("继承选项 · 摄像机"), QStringLiteral("editorCameraInheritance"));
    }
    if (followsMouse(effect.kind)) {
        follow = new QCheckBox(tr("跟随鼠标"), root);
        follow->setObjectName(QStringLiteral("editorEffectFollow"));
        follow->setChecked(trackingEnabled(effect));
        if (camera) {
            follow->setToolTip(tr("关闭后可用取景偏移和关键帧手动构图。"));
        }
        form->addRow(tr("位置跟踪"), follow);
        pane.controls.append(follow);
    }
    if (effect.autoRun != 0) {
        connectAuto = new QCheckBox(tr("平滑衔接相邻的自动效果"), root);
        connectAuto->setObjectName(QStringLiteral("editorEffectConnectAuto"));
        connectAuto->setChecked(effect.connectAuto);
        connectAuto->setToolTip(tr("相接的自动效果不重复入场和退场；关闭后恢复独立的入退场。"));
        form->addRow(tr("连续动画"), connectAuto);
        pane.controls.append(connectAuto);
    }
    const bool textEffect = effect.kind == EffectKind::Label;
    if (textEffect) {
        label = new QLineEdit(effect.text, root);
        label->setObjectName(QStringLiteral("editorEffectText"));
        label->setMaxLength(120);
        form->addRow(tr("显示文字"), label);
        pane.controls.append(label);
    }
    animatedRow(Property::X);
    if (camera) {
        if (effect.kind == EffectKind::Camera) {
            form = fold(main, tr("高级选项"), QStringLiteral("editorCameraAdvanced"));
        }
        panDuration = number(tr("运镜稳定时间"), 60, 2400, effect.camera.settleMs, tr(" 毫秒"));
        panDuration->setObjectName(QStringLiteral("editorCameraSettleMs"));
        sensitivity = number(tr("启动位移阈值"), 1, 45, effect.camera.sensitivity * 100, QStringLiteral(" %"));
        sensitivity->setObjectName(QStringLiteral("editorCameraThreshold"));
        sensitivity->setToolTip(tr("按当前画面尺寸计算净位移。数值越小，镜头越早跟进。"));
        edge = number(tr("边缘缓冲"), 0, 45, effect.camera.edgeMargin * 100, QStringLiteral(" %"));
        edge->setObjectName(QStringLiteral("editorCameraEdgeMargin"));
        edge->setToolTip(tr("进入画面边缘缓冲区时，镜头更快响应。设为 0 时关闭边缘加速。"));
        edgeResponse = number(tr("边缘跟进强度"), 0, 100, effect.camera.edgeResponse * 100, QStringLiteral(" %"));
        edgeResponse->setObjectName(QStringLiteral("editorCameraEdgeResponse"));
        edgeResponse->setToolTip(tr("强度越低，接近画面边缘时越能保持正常的等待时间和运镜速度。"));
        confirm = number(tr("移动确认时间"), 0, 500, effect.camera.confirmMs, tr(" 毫秒"));
        confirm->setObjectName(QStringLiteral("editorCameraConfirmMs"));
        motionCurve = new HydrocapComboBox(root);
        motionCurve->setObjectName(QStringLiteral("editorCameraMotionCurve"));
        motionCurve->addItems({tr("直接跟进"), tr("慢起慢停"), tr("慢起"), tr("慢停")});
        motionCurve->setCurrentIndex(std::clamp(int(effect.camera.motionCurve), 0, 3));
        form->addRow(tr("跟随运镜曲线"), motionCurve);
        pane.controls.append(motionCurve);
        framingX = number(tr("目标在画面中的水平位置"), 10, 90, effect.camera.framing.x() * 100, QStringLiteral(" %"));
        framingY = number(tr("目标在画面中的垂直位置"), 10, 90, effect.camera.framing.y() * 100, QStringLiteral(" %"));
        constrain = new QCheckBox(tr("限制取景不超出素材边缘"), root);
        constrain->setObjectName(QStringLiteral("editorCameraLimit"));
        constrain->setChecked(effect.camera.limitToSource);
        form->addRow(tr("边界"), constrain);
        pane.controls.append(constrain);
        guides = new QCheckBox(tr("在预览中显示取景和跟随辅助线"), root);
        guides->setObjectName(QStringLiteral("editorCameraGuides"));
        guides->setChecked(effect.cameraGuides);
        form->addRow(tr("辅助线"), guides);
        pane.controls.append(guides);
    }
    if (effect.kind == EffectKind::Label) {
        animatedRow(Property::Scale);
    }
    if (hasRadius(effect.kind)) {
        animatedRow(Property::Radius);
    }
    if (effect.kind == EffectKind::Mosaic) {
        block = number(tr("马赛克块大小"), 1, 12, effect.blockSize * 100, QStringLiteral("%"));
    }
    if (hasPropertyGroup(effect.kind, Property::Opacity)) {
        animatedRow(Property::Opacity);
    }
    enterAnimation = new QCheckBox(tr("开始动画"), root);
    enterAnimation->setObjectName(QStringLiteral("editorEffectEnterAnimation"));
    enterAnimation->setChecked(effect.enterAnimation);
    enterAnimation->setToolTip(tr("取消后效果会从片段开始就保持完整，不播放入场动画。"));
    form->addRow(tr("开始动画"), enterAnimation);
    pane.controls.append(enterAnimation);
    exitAnimation = new QCheckBox(tr("退出动画"), root);
    exitAnimation->setObjectName(QStringLiteral("editorEffectExitAnimation"));
    exitAnimation->setChecked(effect.exitAnimation);
    exitAnimation->setToolTip(tr("取消后效果会保持到最后时刻，不播放末尾的淡出动画。"));
    form->addRow(tr("退出动画"), exitAnimation);
    pane.controls.append(exitAnimation);
    animation = number(camera ? tr("入场时长") : tr("动画时长"), 0, 10000, effect.animation, tr(" 毫秒"));
    if (camera) {
        exitDuration = number(tr("退场时长"), 0, 10000, effect.cameraExitMs, tr(" 毫秒"));
    }
    curve = new HydrocapComboBox(root);
    curve->setObjectName(QStringLiteral("editorEffectCurve"));
    curve->addItems({tr("线性"), tr("缓入缓出"), tr("缓出")});
    if (camera) {
        curve->addItem(tr("缓入"));
    }
    curve->setCurrentIndex(effect.curve);
    form->addRow(tr("入退场缓动"), curve);
    pane.controls.append(curve);
    if (effect.kind == EffectKind::Mosaic) {
        for (auto* field : {static_cast<QWidget*>(enterAnimation), static_cast<QWidget*>(exitAnimation),
                            static_cast<QWidget*>(animation), static_cast<QWidget*>(curve)}) {
            field->setEnabled(false);
            field->setToolTip(tr("马赛克遮挡默认全程不透明，避免入场和退场时露出内容。"));
        }
    }
    auto* buttons = pane.buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, root);
    auto* keyframes = pane.curves = buttons->addButton(tr("打开关键帧与曲线"), QDialogButtonBox::ActionRole);
    keyframes->setToolTip(tr("退出试调并打开关键帧面板；未确认的设置不会应用。"));
    auto* validation = pane.validation = new QLabel(root);
    validation->setWordWrap(true);
    validation->hide();
    layout->addWidget(validation);
    layout->addWidget(buttons);
    const auto controlValue = [](QWidget* field) -> QVariant {
        if (const auto* spin = qobject_cast<QDoubleSpinBox*>(field)) return spin->value();
        if (const auto* combo = qobject_cast<QComboBox*>(field)) return combo->currentIndex();
        if (const auto* check = qobject_cast<QCheckBox*>(field)) return check->isChecked();
        return static_cast<QLineEdit*>(field)->text();
    };
    // Compare against the displayed values, not the model values: spin boxes may round
    // or clamp on initialization, and the live target may change after the pane opens.
    QHash<QWidget*, QVariant> displayed;
    for (auto* field : pane.controls) {
        displayed.insert(field, controlValue(field));
    }
    pane.read = [this, displayed = std::move(displayed), controlValue, camera, track, begin, length,
                 label, block, animation, curve, enterAnimation,
                 exitAnimation, connectAuto, follow, exitDuration, panDuration, sensitivity, edge,
                 edgeResponse, confirm, motionCurve, framingX, framingY, constrain, guides]
                (int resolvedIndex) -> std::optional<SettingsValue> {
        if (resolvedIndex < 0 || resolvedIndex >= project.effects.size()) {
            return std::nullopt;
        }
        const auto& live = project.effects.at(resolvedIndex);
        Effect candidate = live;
        const auto changed = [&](QWidget* field) {
            return field && displayed.value(field) != controlValue(field);
        };
        if (changed(track)) candidate.track = track->currentIndex();
        if (changed(begin)) candidate.start = qRound64(begin->value() * 1000);
        if (changed(length)) candidate.length = qRound64(length->value() * 1000);
        if (changed(label)) candidate.text = label->text();
        if (changed(block)) candidate.blockSize = block->value() / 100;
        if (changed(animation)) candidate.animation = qRound(animation->value());
        if (changed(curve)) candidate.curve = curve->currentIndex();
        if (changed(enterAnimation)) candidate.enterAnimation = enterAnimation->isChecked();
        if (changed(exitAnimation)) candidate.exitAnimation = exitAnimation->isChecked();
        if (changed(connectAuto)) candidate.connectAuto = connectAuto->isChecked();
        if (changed(follow)) {
            if (camera && trackingEnabled(live) && !follow->isChecked()) {
                candidate.manualFocus = cameraFocus(project, live,
                    std::clamp(timeline->position, live.start, live.start + live.length - 1));
            }
            setTrackingEnabled(candidate, follow->isChecked());
        }
        if (camera) {
            if (changed(exitDuration)) candidate.cameraExitMs = qRound(exitDuration->value());
            if (changed(panDuration)) candidate.camera.settleMs = qRound(panDuration->value());
            if (changed(sensitivity)) candidate.camera.sensitivity = sensitivity->value() / 100;
            if (changed(edge)) candidate.camera.edgeMargin = edge->value() / 100;
            if (changed(edgeResponse)) candidate.camera.edgeResponse = edgeResponse->value() / 100;
            if (changed(confirm)) candidate.camera.confirmMs = qRound(confirm->value());
            if (changed(motionCurve)) candidate.camera.motionCurve = static_cast<Curve>(motionCurve->currentIndex());
            if (changed(framingX)) candidate.camera.framing.setX(framingX->value() / 100);
            if (changed(framingY)) candidate.camera.framing.setY(framingY->value() / 100);
            if (changed(constrain)) candidate.camera.limitToSource = constrain->isChecked();
            if (changed(guides)) candidate.cameraGuides = guides->isChecked();
        }
        return SettingsValue{std::move(candidate)};
    };
    return pane;
}

SettingsPane HydrocapEditorWindow::Workspace::makeClipSettings(int index, QWidget* parent)
{
    const auto& clip = project.clips.at(index);
    SettingsPane pane;
    auto* root = pane.widget = new QWidget(parent);
    auto* layout = new QVBoxLayout(root);
    auto* form = new QFormLayout;
    layout->addLayout(form);
    auto* start = pane.trimStart = new QDoubleSpinBox(root);
    auto* end = pane.trimEnd = new QDoubleSpinBox(root);
    start->setObjectName(QStringLiteral("editorClipTrimStart"));
    end->setObjectName(QStringLiteral("editorClipTrimEnd"));
    auto* track = new HydrocapComboBox(root);
    track->addItems(project.videoTracks);
    track->setCurrentIndex(std::clamp(clip.track, 0, int(project.videoTracks.size()) - 1));
    for (auto* field : {start, end}) {
        field->setDecimals(3);
        field->setMaximum(clip.length() / 1000.0);
        field->setSuffix(tr(" 秒"));
    }
    end->setValue(end->maximum());
    form->addRow(tr("轨道"), track);
    form->addRow(tr("保留起点"), start);
    form->addRow(tr("保留终点"), end);
    pane.controls = {track, start, end};
    auto* validation = pane.validation = new QLabel(root);
    validation->setWordWrap(true);
    validation->hide();
    layout->addWidget(validation);
    auto* buttons = pane.buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, root);
    layout->addWidget(buttons);
    pane.read = [this, start, end, track, initialEnd = end->value(), initialTrack = track->currentIndex()]
                (int resolvedIndex) -> std::optional<SettingsValue> {
        if (resolvedIndex < 0 || resolvedIndex >= project.clips.size()) {
            return std::nullopt;
        }
        const auto& live = project.clips.at(resolvedIndex);
        const auto liveLength = live.length();
        const auto begin = qRound64(start->value() * 1000);
        const auto finish = end->value() == initialEnd ? liveLength
            : std::min(qRound64(end->value() * 1000), liveLength);
        if (finish - begin < std::min<qint64>(100, liveLength)) {
            return std::nullopt;
        }
        Clip candidate = live;
        if (begin != 0 || finish != liveLength) {
            candidate.slices = section(live, begin, finish);
            candidate.start += begin;
        }
        if (track->currentIndex() != initialTrack) {
            candidate.track = track->currentIndex();
        }
        return SettingsValue{std::move(candidate)};
    };
    return pane;
}

SettingsTarget HydrocapEditorWindow::Workspace::settingsTarget(bool video, int index) const
{
    return {video, index < 0 ? 0 : video
        ? (index < project.clips.size() ? project.clips.at(index).settingsId : 0)
        : (index < project.effects.size() ? project.effects.at(index).settingsId : 0)};
}

int HydrocapEditorWindow::Workspace::settingsIndex(SettingsTarget target) const
{
    if (!target.id) return -1;
    const auto size = target.video ? project.clips.size() : project.effects.size();
    for (int index = 0; index < size; ++index) {
        if (settingsTarget(target.video, index) == target) return index;
    }
    return -1;
}

void HydrocapEditorWindow::Workspace::editProperties(int index)
{
    openSettings(settingsTarget(false, index));
}

void HydrocapEditorWindow::Workspace::editClip(int index)
{
    openSettings(settingsTarget(true, index));
}

void HydrocapEditorWindow::Workspace::attachSettingsPane(SettingsTarget target, bool floating)
{
    const QScopedValueRollback<bool> guard(updatingSettings, true);
    auto& view = floating ? popupSettings : sidebarSettings;
    auto& other = floating ? sidebarSettings : popupSettings;
    auto* layout = floating ? popupSettingsLayout : sidebarSettingsLayout;
    if (view) {
        auto* old = view->pane.widget;
        view.reset();
        layout->removeWidget(old);
        old->hide();
        old->setParent(nullptr);
        old->deleteLater();
    }
    const auto index = settingsIndex(target);
    if (index < 0) return;
    QWidget* parent = floating ? static_cast<QWidget*>(settingsWindow) : effectInspector;
    auto pane = target.video ? makeClipSettings(index, parent) : makeEffectSettings(index, parent);
    pane.widget->setObjectName(QStringLiteral("editorSettingsPane"));
    const auto baseline = settingsValues(pane);
    view.emplace(SettingsView{target, std::move(pane), baseline});
    if (target.video) {
        const auto& clip = project.clips.at(index);
        view->start = clip.start;
        view->length = clip.length();
        view->track = clip.track;
        view->clipsVersion = project.clips;
    } else {
        const auto& effect = project.effects.at(index);
        view->start = effect.start;
        view->length = effect.length;
        view->track = effect.track;
        view->effectsVersion = project.effects;
    }
    auto* panel = view->pane.widget;
    auto* buttons = view->pane.buttons;
    if (!floating) {
        buttons->button(QDialogButtonBox::Ok)->setText(tr("应用"));
        buttons->button(QDialogButtonBox::Cancel)->setText(tr("还原"));
    }
    for (auto* field : view->pane.controls) {
        const auto edit = [this, floating, panel, field] { settingsFieldChanged(floating, panel, field); };
        if (auto* number = qobject_cast<QDoubleSpinBox*>(field)) {
            QObject::connect(number, &QDoubleSpinBox::valueChanged, panel, edit);
        } else if (auto* choice = qobject_cast<QComboBox*>(field)) {
            QObject::connect(choice, &QComboBox::currentIndexChanged, panel, edit);
        } else if (auto* check = qobject_cast<QCheckBox*>(field)) {
            QObject::connect(check, &QCheckBox::toggled, panel, edit);
        } else if (auto* text = qobject_cast<QLineEdit*>(field)) {
            QObject::connect(text, &QLineEdit::textChanged, panel, edit);
        }
    }
    for (int i = 0; i < int(Property::Count); ++i) {
        const auto property = static_cast<Property>(i);
        if (auto* field = view->pane.animatedFields[i]) {
            QObject::connect(field, &QDoubleSpinBox::valueChanged, panel,
                             [this, target, floating, property](double value) {
                editNativeProperty(target, floating, property, value);
            });
        }
        if (auto* key = view->pane.keyButtons[i]) {
            QObject::connect(key, &QToolButton::clicked, panel, [this, target, floating, property] {
                editNativeProperty(target, floating, property, std::nullopt);
            });
        }
    }
    QObject::connect(buttons, &QDialogButtonBox::accepted, panel, [this, floating] {
        if (saveSettings(floating) && floating) settingsWindow->hide();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, panel, [this, floating] {
        if (floating) settingsWindow->hide();
        resetSettings(floating);
    });
    if (view->pane.curves) {
        QObject::connect(view->pane.curves, &QPushButton::clicked, panel, [this, target] {
            if (!confirmUnsavedSettings()) return;
            const int selected = settingsIndex(target);
            if (selected < 0) return;
            timeline->selectedEffect = selected;
            timeline->selectedClips.clear();
            if (settingsWindow) settingsWindow->hide();
            showAnimationPanel();
            update();
        });
    }
    if (settingsOwner && *settingsOwner != floating && other && other->target == target) {
        writeSettingsValues(view->pane, settingsValues(other->pane));
    }
    layout->addWidget(panel);
    panel->show();
    refreshPropertyRows(*view, floating);
}

void HydrocapEditorWindow::Workspace::updateSettingsSidebar()
{
    if (updatingSettings || !sidebarSettingsLayout) return;
    const auto selection = timeline->selectedEffect >= 0 ? settingsTarget(false, timeline->selectedEffect)
        : timeline->selectedClips.size() == 1 ? settingsTarget(true, *timeline->selectedClips.begin())
                                             : SettingsTarget{};
    const bool pinned = settingsOwner && !*settingsOwner && sidebarSettings;
    const auto target = pinned ? sidebarSettings->target : selection;
    const auto* focus = QApplication::focusWidget();
    const bool editingSidebar = sidebarSettings && focus && sidebarSettings->pane.widget->isAncestorOf(focus);
    const bool stale = sidebarSettings && !editingSidebar && !settingsOwner
        && (target.video ? sidebarSettings->clipsVersion.constData() != project.clips.constData()
                         : sidebarSettings->effectsVersion.constData() != project.effects.constData());
    if ((!sidebarSettings && target.id) || (sidebarSettings && (sidebarSettings->target != target || stale))) {
        attachSettingsPane(target, false);
    }
    if (!sidebarSettings) return;
    const bool anotherDraft = settingsOwner && *settingsOwner && popupSettings
        && popupSettings->target != sidebarSettings->target;
    sidebarSettings->pane.widget->setEnabled(!anotherDraft);
    if (pinned && selection != target) {
        inspectorHint->setText(tr("下方仍是未应用的设置；应用或还原后切换。"));
    } else if (anotherDraft) {
        inspectorHint->setText(tr("请先处理独立设置窗口里的未保存修改。"));
    }
    if (target.video && !anotherDraft && (!pinned || selection == target)) {
        inspectorTitle->setText(tr("视频属性"));
        inspectorHint->clear();
    }
}

void HydrocapEditorWindow::Workspace::openSettings(SettingsTarget target)
{
    if (settingsIndex(target) < 0) return;
    if (settingsWindow && settingsWindow->isVisible() && popupSettings && popupSettings->target == target) {
        settingsWindow->raise();
        settingsWindow->activateWindow();
        return;
    }
    if (settingsOwner) {
        const auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
        if (owner && owner->target != target && !confirmUnsavedSettings()) return;
    }
    const auto index = settingsIndex(target);
    if (index < 0) return;
    stop();
    if (!settingsWindow) {
        settingsWindow = new ModelessSettingsDialog(&window);
        popupSettingsLayout = new QVBoxLayout(settingsWindow);
        settingsWindow->mayClose = [this] {
            if (!settingsOwner) return true;
            const auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
            return !owner || !popupSettings || owner->target != popupSettings->target || confirmUnsavedSettings();
        };
        QObject::connect(settingsWindow, &QDialog::rejected, &window, [this] { resetSettings(true); });
    }
    timeline->selectedEffect = target.video ? -1 : index;
    timeline->selectedClips.clear();
    if (target.video) {
        timeline->selectedClips.insert(index);
        timeline->activeVideoTrack = project.clips.at(index).track;
    } else {
        timeline->activeTrack = project.effects.at(index).track;
    }
    attachSettingsPane(target, true);
    settingsWindow->setWindowTitle(target.video ? tr("编辑素材区间") : effectName(project.effects.at(index).kind));
    if (!settingsWindow->isVisible()) {
        settingsWindow->setMinimumSize(290, target.video ? 160 : 280);
        settingsWindow->resize(380, target.video ? 220 : 490);
        placeSettingsWindow(*settingsWindow);
    }
    settingsWindow->show();
    settingsWindow->raise();
    settingsWindow->activateWindow();
    update();
}

std::optional<SettingsValue> HydrocapEditorWindow::Workspace::checkedSettings(SettingsView& view)
{
    const auto index = settingsIndex(view.target);
    QString message;
    std::optional<SettingsValue> candidate;
    if (index < 0) {
        message = tr("此片段已不存在，不能应用这些设置。");
    } else {
        const auto start = view.target.video ? project.clips.at(index).start : project.effects.at(index).start;
        const auto length = view.target.video ? project.clips.at(index).length() : project.effects.at(index).length;
        const auto track = view.target.video ? project.clips.at(index).track : project.effects.at(index).track;
        if (start != view.start || length != view.length || track != view.track) {
            message = tr("片段已在时间线上移动或裁剪，请还原试调后重新编辑。");
        } else {
            candidate = view.pane.read(index);
            if (!candidate) {
                message = tr("请选择有效的素材区间。");
            } else {
                if (!view.target.video) applyAnimatedSettings(std::get<Effect>(*candidate), view.target);
                if (view.target.video ? !project.canPlaceClip(std::get<Clip>(*candidate), index)
                                      : !project.canPlace(std::get<Effect>(*candidate), index)) {
                    message = tr("新位置与同轨片段重叠，或超出了有效范围。");
                }
            }
        }
    }
    for (auto* other : {&sidebarSettings, &popupSettings}) {
        if (*other && (*other)->target == view.target) {
            (*other)->pane.validation->setText(message);
            (*other)->pane.validation->setVisible(!message.isEmpty());
            (*other)->pane.buttons->button(QDialogButtonBox::Ok)->setEnabled(message.isEmpty());
        }
    }
    return message.isEmpty() ? candidate : std::nullopt;
}

void HydrocapEditorWindow::Workspace::settingsFieldChanged(bool floating, QWidget* pane, QWidget* field)
{
    auto& view = floating ? popupSettings : sidebarSettings;
    auto& other = floating ? sidebarSettings : popupSettings;
    if (updatingSettings || !view || view->pane.widget != pane) return;
    const auto values = settingsValues(view->pane);
    if (settingsOwner && *settingsOwner != floating && other && other->target != view->target) {
        writeSettingsValues(view->pane, view->original);
        return;
    }
    if (other && other->target == view->target) {
        writeSettingsValues(other->pane, values);
    }
    if (values == view->original && (!animatedSettings || animatedSettings->target != view->target)) {
        resetSettings(floating);
        return;
    }
    if (timer->isActive()) stop();
    settingsOwner = floating;
    updateSettingsTrial(field);
    updateAnimationPanel();
}

void HydrocapEditorWindow::Workspace::updateSettingsTrial(QWidget* field)
{
    if (!settingsOwner) return;
    auto& view = *settingsOwner ? popupSettings : sidebarSettings;
    if (!view) return;
    auto candidate = checkedSettings(*view);
    if (!candidate) return;
    beginSettingsPreview();
    Project draft = project;
    const auto index = settingsIndex(view->target);
    const auto playhead = timeline->position;
    qint64 at;
    if (view->target.video) {
        auto clip = std::get<Clip>(std::move(*candidate));
        const auto first = clip.start;
        const auto last = clip.end() - 1;
        at = field == view->pane.trimStart ? first : field == view->pane.trimEnd ? last
            : std::clamp(playhead, first, last);
        draft.clips[index] = std::move(clip);
        const auto duration = draft.duration();
        for (auto& effect : draft.effects) {
            effect.length = std::min(effect.length, duration - effect.start);
        }
        draft.effects.removeIf([](const Effect& effect) { return effect.length < 100; });
    } else {
        auto effect = std::get<Effect>(std::move(*candidate));
        at = playhead > effect.start && playhead < effect.start + effect.length
            ? playhead : effect.start + effect.length / 2;
        draft.effects[index] = std::move(effect);
    }
    showSettingsPreview(std::move(draft), at);
}

bool HydrocapEditorWindow::Workspace::saveSettings(bool floating)
{
    auto& view = floating ? popupSettings : sidebarSettings;
    if (!view) return false;
    if (!settingsOwner) return true;
    auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
    if (!owner || owner->target != view->target) return false;
    auto value = checkedSettings(*owner);
    if (!value) return false;
    const auto target = owner->target;
    const auto index = settingsIndex(target);
    stop();
    if (target.video) {
        auto candidate = std::get<Clip>(std::move(*value));
        timeline->activeVideoTrack = candidate.track;
        project.clips[index] = std::move(candidate);
        fitEffectsToDuration();
    } else {
        auto candidate = std::get<Effect>(std::move(*value));
        timeline->activeTrack = candidate.track;
        project.effects[index] = std::move(candidate);
    }
    timeline->resetHover();
    resetSettings(floating);
    return true;
}

void HydrocapEditorWindow::Workspace::resetSettings(bool floating)
{
    auto& view = floating ? popupSettings : sidebarSettings;
    if (!view) return;
    const auto target = view->target;
    if (settingsOwner) {
        const auto& owner = *settingsOwner ? popupSettings : sidebarSettings;
        if (!owner || owner->target != target) return;
        settingsOwner.reset();
    }
    if (animatedSettings && animatedSettings->target == target) animatedSettings.reset();
    const bool hadPreview = settingsPreview.has_value();
    if (hadPreview) stop();
    const bool hadInline = sidebarSettings && sidebarSettings->target == target;
    const bool hadPopup = popupSettings && popupSettings->target == target;
    if (hadInline) attachSettingsPane(target, false);
    if (hadPopup) attachSettingsPane(target, true);
    if (hadPreview) endSettingsPreview();
    else update();
}

bool HydrocapEditorWindow::Workspace::confirmUnsavedSettings()
{
    if (!settingsOwner) return true;
    const bool floating = *settingsOwner;
    QWidget* parent = settingsWindow && settingsWindow->isVisible() ? static_cast<QWidget*>(settingsWindow) : &window;
    QMessageBox prompt(QMessageBox::Question, tr("未保存的设置"), tr("当前设置有未保存的修改。要先保存吗？"),
                       QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, parent);
    prompt.setObjectName(QStringLiteral("editorUnsavedSettingsPrompt"));
    prompt.button(QMessageBox::Save)->setText(tr("保存"));
    prompt.button(QMessageBox::Discard)->setText(tr("放弃修改"));
    prompt.button(QMessageBox::Cancel)->setText(tr("取消"));
    prompt.setDefaultButton(QMessageBox::Save);
    prompt.setEscapeButton(QMessageBox::Cancel);
    switch (prompt.exec()) {
    case QMessageBox::Save: return saveSettings(floating);
    case QMessageBox::Discard: resetSettings(floating); return true;
    default: return false;
    }
}

bool HydrocapEditorWindow::Workspace::closeSettings()
{
    if (!confirmUnsavedSettings()) return false;
    if (settingsWindow) settingsWindow->hide();
    if (popupSettings) attachSettingsPane({}, true);
    return true;
}

void HydrocapEditorWindow::Workspace::fitEffectsToDuration()
{
    const auto duration = project.duration();
    const int originalSelection = timeline->selectedEffect;
    int selected = originalSelection;
    bool adjusted = false;
    const auto removeEffect = [this, &selected, &adjusted](int index) {
        project.effects.removeAt(index);
        adjusted = true;
        if (selected == index) {
            selected = -1;
        } else if (selected > index) {
            --selected;
        }
    };
    for (int index = project.effects.size() - 1; index >= 0; --index) {
        auto& effect = project.effects[index];
        if (effect.start >= duration) {
            removeEffect(index);
            continue;
        }
        if (effect.start + effect.length > duration) {
            effect.length = duration - effect.start;
            adjusted = true;
        }
        if (effect.length < 100) {
            removeEffect(index);
        }
    }
    timeline->selectedEffect = selected;
    if (timeline->rangeBegin >= 0) {
        timeline->rangeBegin = std::min(timeline->rangeBegin, duration);
    }
    if (timeline->rangeEnd >= 0) {
        timeline->rangeEnd = std::min(timeline->rangeEnd, duration);
    }
    if (adjusted) {
        status->setText(tr("效果已随素材时长自动调整。"));
        timeline->resetHover();
    }
}

void HydrocapEditorWindow::Workspace::split()
{
    if (timeline->selectedEffect >= 0 && timeline->selectedEffect < project.effects.size()) {
        cutAt(timeline->position,
              int(project.videoTracks.size()) + project.effects[timeline->selectedEffect].track);
    } else if (!timeline->selectedClips.isEmpty()) {
        cutAt(timeline->position, project.clips[*timeline->selectedClips.begin()].track);
    } else {
        cutAt(timeline->position, timeline->activeVideoTrack);
    }
}

void HydrocapEditorWindow::Workspace::cutAt(qint64 at, int row)
{
    stop();
    if (row < int(project.videoTracks.size())) {
        const int index = project.clipIndexAt(at, row);
        if (index < 0) {
            showErrorNotice(&window, tr("剪辑提示"), tr("当前位置没有素材可剪开。"));
            return;
        }
        const auto clip = project.clips[index];
        const qint64 point = at - clip.start;
        const qint64 minPiece = std::min<qint64>(100, clip.length() / 2);
        if (point < minPiece || clip.length() - point < minPiece) {
            showErrorNotice(&window, tr("剪辑提示"), tr("剪开位置离素材端点太近（至少需要 100 毫秒）。"));
            return;
        }
        Clip left{section(clip, 0, point), clip.start};
        Clip right{section(clip, point, clip.length()), clip.start + point};
        left.track = clip.track;
        right.track = clip.track;
        left.settingsId = clip.settingsId;
        right.settingsId = newSettingsId();
        project.clips[index] = left;
        project.clips.insert(index + 1, right);
        timeline->selectedClips = {index, index + 1};
        timeline->selectedEffect = -1;
        timeline->resetHover();
        status->clear();
        update();
        return;
    }
    const int track = row - int(project.videoTracks.size());
    if (track < 0 || track >= project.tracks.size()) {
        showErrorNotice(&window, tr("剪辑提示"), tr("当前位置没有可剪开的效果。"));
        return;
    }
    for (int index = 0; index < project.effects.size(); ++index) {
        auto& effect = project.effects[index];
        if (effect.track != track || at <= effect.start
            || at >= effect.start + effect.length) {
            continue;
        }
        const qint64 point = at - effect.start;
        const qint64 originalLength = effect.length;
        if (point < 100 || originalLength - point < 100) {
            showErrorNotice(&window, tr("剪辑提示"), tr("剪开位置离效果端点太近（至少需要 100 毫秒）。"));
            return;
        }
        Effect right = effect;
        right.settingsId = newSettingsId();
        effect.length = point;
        right.start = at;
        right.length = originalLength - point;
        rebaseEffectContent(right, point);
        project.effects.append(right);
        timeline->selectedEffect = index;
        timeline->activeTrack = track;
        timeline->resetHover();
        status->clear();
        update();
        return;
    }
    showErrorNotice(&window, tr("剪辑提示"), tr("当前位置没有可剪开的效果。"));
}

void HydrocapEditorWindow::Workspace::merge()
{
    stop();
    auto selected = timeline->selectedClips.values();
    if (selected.size() < 2) {
        showErrorNotice(&window, tr("剪辑提示"), tr("按住 Ctrl 选择时间上首尾相接的两个或更多素材。"));
        return;
    }
    std::sort(selected.begin(), selected.end(), [this](int a, int b) {
        return project.clips[a].start < project.clips[b].start;
    });
    for (int i = 1; i < selected.size(); ++i) {
        if (project.clips[selected[i]].track != project.clips[selected.front()].track
            || project.clips[selected[i]].start != project.clips[selected[i - 1]].end()) {
            showErrorNotice(&window, tr("剪辑提示"), tr("只能合并同一轨道上时间首尾相接的素材。"));
            return;
        }
    }
    const int first = selected.front();
    Clip merged = project.clips[first];
    for (int i = 1; i < selected.size(); ++i) {
        merged.slices.append(project.clips[selected[i]].slices);
    }
    auto removed = selected;
    std::sort(removed.begin(), removed.end(), std::greater<int>());
    for (const int index : removed) {
        project.clips.removeAt(index);
    }
    int newIndex = first;
    for (const int index : removed) {
        if (index < first) {
            --newIndex;
        }
    }
    project.clips.insert(newIndex, merged);
    timeline->selectedClips = {newIndex};
    timeline->selectedEffect = -1;
    timeline->resetHover();
    status->clear();
    update();
}

void HydrocapEditorWindow::Workspace::remove()
{
    stop();
    if (timeline->selectedEffect < 0 && timeline->selectedClips.isEmpty()) {
        showErrorNotice(&window, tr("剪辑提示"), tr("请选择要删除的素材或效果。"));
        return;
    }
    if (timeline->selectedEffect >= 0) {
        project.effects.removeAt(timeline->selectedEffect);
        timeline->selectedEffect = -1;
    } else {
        auto selected = timeline->selectedClips.values();
        std::sort(selected.begin(), selected.end(), std::greater<int>());
        for (const auto index : selected) {
            project.clips.removeAt(index);
        }
        timeline->selectedClips.clear();
        fitEffectsToDuration();
    }
    timeline->resetHover();
    seek(timeline->position);
}

QPair<qint64, qint64> HydrocapEditorWindow::Workspace::selection() const
{
    if (timeline->selectedEffect >= 0) {
        const auto& effect = project.effects[timeline->selectedEffect];
        return {effect.start, effect.start + effect.length};
    }
    qint64 from = -1;
    qint64 to = 0;
    for (int index = 0; index < project.clips.size(); ++index) {
        if (!timeline->selectedClips.contains(index)) {
            continue;
        }
        const auto& clip = project.clips[index];
        from = from < 0 ? clip.start : std::min(from, clip.start);
        to = std::max(to, clip.end());
    }
    return from < 0 ? QPair<qint64, qint64>{0, 0} : QPair<qint64, qint64>{from, to};
}

QSize HydrocapEditorWindow::Workspace::canvasSize() const
{
    auto source = assetCache.value(original).videoSize;
    if (!source.isValid() && !project.clips.isEmpty()) {
        source = project.clips.first().slices.first().asset.videoSize;
    }
    if (!source.isValid()) {
        return renderSize;
    }
    return {std::max(2, source.width() & ~1), std::max(2, source.height() & ~1)};
}

void HydrocapEditorWindow::Workspace::exportVideo()
{
    qInfo().noquote() << "[editor] 导出按钮触发 running=" << exportWatcher->isRunning()
                      << "duration=" << project.duration();
    if (exportWatcher->isRunning()) {
        cancelled.store(true);
        exportButton->setEnabled(false);
        return;
    }
    if (project.duration() <= 0) {
        qWarning().noquote() << "[editor] 导出被忽略：项目时长为 0";
        showErrorNotice(&window, tr("剪辑提示"), tr("请先添加视频素材。"));
        return;
    }
    stop();
    QDialog dialog(&window);
    dialog.setWindowTitle(tr("导出选项"));
    auto* form = new QFormLayout(&dialog);
    auto* format = new HydrocapComboBox(&dialog);
    format->setObjectName(QStringLiteral("editorExportFormat"));
    format->addItems({QStringLiteral("MP4"), QStringLiteral("MKV"), QStringLiteral("WebM")});
    auto* scope = new HydrocapComboBox(&dialog);
    scope->setObjectName(QStringLiteral("editorExportScope"));
    scope->addItems({tr("完整导出"), tr("区间导出"), tr("选中范围导出")});
    auto* from = new QDoubleSpinBox(&dialog);
    auto* to = new QDoubleSpinBox(&dialog);
    for (auto* field : {from, to}) {
        field->setDecimals(3);
        field->setMaximum(project.duration() / 1000.0);
        field->setSuffix(tr(" 秒"));
    }
    const auto updateRange = [this, scope, from, to] {
        QPair<qint64, qint64> span{0, project.duration()};
        if (scope->currentIndex() == 1) {
            span.first = std::max(qint64(0), timeline->rangeBegin);
            span.second = timeline->rangeEnd < 0 ? span.second : timeline->rangeEnd;
        } else if (scope->currentIndex() == 2) {
            span = selection();
        }
        from->setValue(span.first / 1000.0);
        to->setValue(span.second / 1000.0);
        from->setEnabled(scope->currentIndex() == 1);
        to->setEnabled(scope->currentIndex() == 1);
    };
    QObject::connect(scope, &QComboBox::currentIndexChanged, &dialog, updateRange);
    updateRange();
    auto* resolution = new HydrocapComboBox(&dialog);
    const QSize native = canvasSize();
    resolution->addItem(tr("原始画布 (%1 × %2)").arg(native.width()).arg(native.height()), native);
    for (int height : {720, 1080}) {
        const QSize size(std::max(2, qRound(native.width() * double(height) / native.height()) & ~1),
                         height);
        if (size != native) {
            resolution->addItem(tr("%1 × %2").arg(size.width()).arg(size.height()), size);
        }
    }
    auto* fpsBox = new HydrocapComboBox(&dialog);
    fpsBox->setObjectName(QStringLiteral("editorExportFps"));
    const int nativeFps = sourceNativeFps();
    fpsBox->addItem(tr("原始帧率 (%1 fps)").arg(nativeFps), nativeFps);
    for (int presetFps : {24, 30, 60}) {
        if (presetFps != nativeFps) {
            fpsBox->addItem(tr("%1 fps").arg(presetFps), presetFps);
        }
    }
    auto* qualityBox = new HydrocapComboBox(&dialog);
    qualityBox->setObjectName(QStringLiteral("editorExportQuality"));
    qualityBox->addItem(tr("标准（推荐）"), int(media::HydrocapExportQuality::Medium));
    qualityBox->addItem(tr("高画质"), int(media::HydrocapExportQuality::High));
    qualityBox->addItem(tr("小体积"), int(media::HydrocapExportQuality::Low));
    auto* encoderBox = new HydrocapComboBox(&dialog);
    encoderBox->setObjectName(QStringLiteral("editorExportEncoder"));
    encoderBox->addItem(tr("自动"), int(media::HydrocapExportEncoder::Auto));
    encoderBox->addItem(tr("硬件优先"), int(media::HydrocapExportEncoder::Hardware));
    encoderBox->addItem(tr("软件兼容"), int(media::HydrocapExportEncoder::Software));
    form->addRow(tr("格式"), format);
    form->addRow(tr("分辨率"), resolution);
    form->addRow(tr("帧率"), fpsBox);
    form->addRow(tr("画质"), qualityBox);
    form->addRow(tr("编码器"), encoderBox);
    form->addRow(tr("范围"), scope);
    form->addRow(tr("起点"), from);
    form->addRow(tr("终点"), to);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    const qint64 start = qRound64(from->value() * 1000);
    const qint64 end = qRound64(to->value() * 1000);
    if (end <= start) {
        showErrorNotice(&window, tr("剪辑提示"), tr("请选中素材或效果，或设置有效的导出区间。"));
        return;
    }
    const int chosenFps = std::clamp(fpsBox->currentData().toInt(), 1, 120);
    media::HydrocapExportOptions exportOptions;
    exportOptions.quality =
        static_cast<media::HydrocapExportQuality>(qualityBox->currentData().toInt());
    exportOptions.encoder =
        static_cast<media::HydrocapExportEncoder>(encoderBox->currentData().toInt());
    const auto suffix = format->currentText().toLower();
    qInfo().noquote() << "[editor] 导出参数 format=" << format->currentText()
                      << "scope=" << scope->currentText() << "range=" << start << "-" << end
                      << "resolution=" << resolution->currentData().toSize()
                      << "fps=" << chosenFps;
    const QFileInfo source(original);
    exportPath = QFileDialog::getSaveFileName(&window, tr("保存导出视频"),
        source.dir().filePath(source.completeBaseName() + QStringLiteral("_edit.") + suffix),
        tr("视频 (*.%1)").arg(suffix), nullptr, QFileDialog::DontUseNativeDialog);
    if (exportPath.isEmpty()) {
        return;
    }
    if (!exportPath.endsWith(QLatin1Char('.') + suffix, Qt::CaseInsensitive)) {
        exportPath += QLatin1Char('.') + suffix;
    }
    if (QFileInfo::exists(exportPath) && !QFile::remove(exportPath)) {
        showErrorNotice(&window, tr("剪辑提示"), tr("无法覆盖已有文件：%1").arg(QDir::toNativeSeparators(exportPath)));
        return;
    }
    cancelled.store(false);
    exportProgress.store(0);
    qInfo().noquote() << "[editor] 导出线程启动 path=" << exportPath;
    setEditorButtonIcon(exportButton, icon(HydrocapIcon::Stop), tr("取消导出"));
    exportButton->setText(tr("取消导出"));
    exportTimer->start();
    const ExportRequest request{project, start, end, exportPath, resolution->currentData().toSize(),
                                chosenFps, exportOptions};
    exportWatcher->setFuture(QtConcurrent::run([this, request] {
        return exportProject(request, cancelled, exportProgress);
    }));
}

HydrocapEditorWindow::HydrocapEditorWindow(QWidget* parent)
    : QDialog(parent, Qt::Window | Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint),
      m_workspace(std::make_unique<Workspace>(*this))
{
    connect(this, &QDialog::finished, this, [this] { m_workspace->releaseMedia(); });
}

void HydrocapEditorWindow::resizeEvent(QResizeEvent* event)
{
    QDialog::resizeEvent(event);
    if (m_workspace) {
        m_workspace->relayout();
    }
}

void HydrocapEditorWindow::done(int result)
{
    if (!m_workspace || m_workspace->closeSettings()) QDialog::done(result);
}

HydrocapEditorWindow::~HydrocapEditorWindow() = default;

void HydrocapEditorWindow::openRecording(const QString& path, const QString& directory)
{
    qInfo().noquote() << "[editor] 打开剪辑窗口 path=" << path << "directory=" << directory;
    m_workspace->open(path, directory);
    if (isMinimized()) {
        showNormal();
    } else {
        show();
    }
    raise();
    activateWindow();
}

bool HydrocapEditorWindow::undo()
{
    return m_workspace != nullptr && m_workspace->undoEdit();
}

bool HydrocapEditorWindow::redo()
{
    return m_workspace != nullptr && m_workspace->redoEdit();
}

bool HydrocapEditorWindow::canUndo() const
{
    return m_workspace != nullptr && m_workspace->history.canUndo();
}

bool HydrocapEditorWindow::canRedo() const
{
    return m_workspace != nullptr && m_workspace->history.canRedo();
}

bool HydrocapEditorWindow::saveProjectToFile(const QString& filePath, QString* error)
{
    return m_workspace != nullptr && m_workspace->saveProjectFile(filePath, error);
}

bool HydrocapEditorWindow::openProjectFromFile(const QString& filePath, QString* error)
{
    return m_workspace != nullptr && m_workspace->loadProjectFile(filePath, error);
}

void HydrocapEditorWindow::openSubtitleDialog()
{
    if (m_workspace != nullptr) {
        m_workspace->openSubtitleDialog();
    }
}

} // namespace hydrocap::gui
