#pragma once

/**
 * @file hydrocapeditortimeline.h
 * @brief 剪辑器素材/效果库列表与多轨时间线控件（结构拆分自 hydrocapeditorwindow.cpp）。
 */

#include "gui/hydrocapeditormodel.h"
#include "gui/hydrocapeditorrenderer.h"

#include <QApplication>
#include <QContextMenuEvent>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QInputDialog>
#include <QKeyEvent>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPolygonF>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSlider>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QVector>
#include <QWheelEvent>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace hydrocap::gui::editor {

class Timeline;

class Library final : public QListWidget {
public:
    explicit Library(QString type, QWidget* parent = nullptr)
        : QListWidget(parent), m_type(std::move(type))
    {
        setDragEnabled(true);
        setUniformItemSizes(true);
    }

    void setConfigureDropTarget(Timeline* target);

protected:
    void startDrag(Qt::DropActions) override
    {
        if (!currentItem()) {
            return;
        }
        QDrag drag(this);
        auto* mime = new QMimeData;
        mime->setData(m_type, currentItem()->data(Qt::UserRole).toString().toUtf8());
        drag.setMimeData(mime);
        drag.exec(Qt::CopyAction);
    }

    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    bool updateConfigureDrag(const QPoint& global, Qt::KeyboardModifiers modifiers, bool drop);
    void clearConfigureDrag();

    QString m_type;
    QPointer<Timeline> m_timeline;
    std::unique_ptr<QMimeData> m_rightMime;
    QPoint m_rightPress;
    bool m_rightPressed{false};
    bool m_rightDragging{false};
    bool m_overTimeline{false};
};

class EffectDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        return {option.rect.width(), 72};
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override
    {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        const QPalette& pal = option.palette;
        const QColor base = pal.color(QPalette::Base);
        const QColor window = pal.color(QPalette::Window);
        const QColor text = pal.color(QPalette::Text);
        const QColor highlight = pal.color(QPalette::Highlight);
        const QColor cardBase = mixColor(base, window, 0.25);
        const QColor border = mixColor(base, text, 0.20);
        const QColor muted = mixColor(text, base, 0.42);
        const QRectF card = QRectF(option.rect).adjusted(4, 3, -4, -3);
        const bool hovered = option.state & QStyle::State_MouseOver;
        const bool selected = option.state & QStyle::State_Selected;
        painter->fillRect(QRectF(option.rect), base);
        painter->setPen(QPen(selected ? highlight : border, selected ? 1.5 : 1.0));
        painter->setBrush(selected ? mixColor(cardBase, highlight, 0.22)
                                   : (hovered ? mixColor(cardBase, highlight, 0.10) : cardBase));
        painter->drawRoundedRect(card, 8, 8);
        const auto kind = static_cast<EffectKind>(index.data(Qt::UserRole).toInt());
        const QRectF icon(card.left() + 10, card.top() + (card.height() - 38) / 2, 38, 38);
        painter->setPen(QPen(selected ? highlight : mixColor(base, text, 0.24), 1));
        painter->setBrush(mixColor(base, text, selected ? 0.09 : 0.05));
        painter->drawRoundedRect(icon, 10, 10);
        painter->setPen(QPen(selected ? highlight : mixColor(text, base, 0.10), 1.8));
        painter->setBrush(Qt::NoBrush);
        const QPointF c = icon.center();
        switch (kind) {
        case EffectKind::Zoom:
            painter->drawEllipse(c + QPointF(-2, -2), 7, 7);
            painter->drawLine(c + QPointF(3, 3), c + QPointF(10, 10));
            break;
        case EffectKind::Camera:
            painter->drawRoundedRect(QRectF(c.x() - 11, c.y() - 8, 22, 16), 3, 3);
            painter->drawEllipse(c, 4.5, 4.5);
            break;
        case EffectKind::Circle:
            painter->drawEllipse(c, 10, 10);
            painter->drawEllipse(c, 4, 4);
            break;
        case EffectKind::Key:
            painter->drawRoundedRect(QRectF(c.x() - 11, c.y() - 8, 22, 16), 4, 4);
            painter->drawLine(c + QPointF(-5, 1), c + QPointF(5, 1));
            break;
        case EffectKind::Mosaic:
            for (int row = 0; row < 2; ++row) {
                for (int column = 0; column < 2; ++column) {
                    const QRectF square(c.x() - 10 + column * 11, c.y() - 10 + row * 11, 9, 9);
                    painter->drawRect(square);
                }
            }
            break;
        case EffectKind::Flash:
            for (int ray = 0; ray < 8; ++ray) {
                const double angle = ray * 3.14159265358979323846 / 4;
                painter->drawLine(c + QPointF(4 * std::cos(angle), 4 * std::sin(angle)),
                                  c + QPointF(11 * std::cos(angle), 11 * std::sin(angle)));
            }
            painter->drawEllipse(c, 3, 3);
            break;
        case EffectKind::Label: {
            QFont glyph = option.font;
            glyph.setBold(true);
            glyph.setPixelSize(20);
            painter->setFont(glyph);
            painter->drawText(icon, Qt::AlignCenter, QStringLiteral("T"));
            break;
        }
        }
        QFont title = option.font;
        title.setBold(true);
        title.setPixelSize(13);
        painter->setFont(title);
        painter->setPen(text);
        const double textLeft = icon.right() + 10;
        const double textWidth = std::max(10.0, card.right() - textLeft - 8);
        painter->drawText(QRectF(textLeft, card.top() + 6, textWidth, 20),
                          Qt::AlignLeft | Qt::AlignVCenter, index.data(Qt::DisplayRole).toString());
        QFont description = option.font;
        description.setPixelSize(11);
        painter->setFont(description);
        painter->setPen(muted);
        painter->drawText(QRectF(textLeft, card.top() + 27, textWidth, card.height() - 32),
                          Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap,
                          index.data(effectDescriptionRole).toString());
        painter->restore();
    }
};

class AssetDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        return {option.rect.width(), 84};
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override
    {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        const QPalette& pal = option.palette;
        const QColor base = pal.color(QPalette::Base);
        const QColor window = pal.color(QPalette::Window);
        const QColor text = pal.color(QPalette::Text);
        const QColor highlight = pal.color(QPalette::Highlight);
        const QColor cardBase = mixColor(base, window, 0.20);
        const QColor border = mixColor(base, text, 0.18);
        const QColor muted = mixColor(text, base, 0.45);
        const QRectF card = QRectF(option.rect).adjusted(4, 3, -4, -3);
        const bool hovered = option.state & QStyle::State_MouseOver;
        const bool selected = option.state & QStyle::State_Selected;
        painter->fillRect(QRectF(option.rect), base);
        painter->setPen(QPen(selected ? highlight : border, selected ? 1.5 : 1.0));
        painter->setBrush(selected ? mixColor(cardBase, highlight, 0.22)
                                   : (hovered ? mixColor(cardBase, highlight, 0.10) : cardBase));
        painter->drawRoundedRect(card, 8, 8);
        const QRectF thumb(card.left() + 8, card.top() + (card.height() - 63) / 2, 112, 63);
        const QImage image = index.data(assetThumbRole).value<QImage>();
        if (image.isNull()) {
            QLinearGradient gradient(thumb.topLeft(), thumb.bottomRight());
            gradient.setColorAt(0, mixColor(base, text, 0.10));
            gradient.setColorAt(1, mixColor(base, text, 0.04));
            painter->setBrush(gradient);
            painter->setPen(QPen(border, 1));
            painter->drawRoundedRect(thumb, 6, 6);
            painter->setPen(QPen(muted, 1.6));
            painter->setBrush(Qt::NoBrush);
            const QPointF c = thumb.center();
            painter->drawRoundedRect(QRectF(c.x() - 17, c.y() - 12, 34, 24), 4, 4);
            painter->drawLine(c + QPointF(-9, -2), c + QPointF(9, -2));
            painter->drawLine(c + QPointF(-9, 4), c + QPointF(9, 4));
        } else {
            painter->setBrush(Qt::NoBrush);
            painter->setPen(QPen(mixColor(base, text, 0.25), 1));
            painter->drawRoundedRect(thumb, 6, 6);
            QPainterPath clip;
            clip.addRoundedRect(thumb, 6, 6);
            painter->setClipPath(clip);
            const QSize scaled = image.size().scaled(thumb.size().toSize(), Qt::KeepAspectRatioByExpanding);
            const QRectF target(QPointF(thumb.center().x() - scaled.width() / 2.0,
                                        thumb.center().y() - scaled.height() / 2.0), QSizeF(scaled));
            painter->drawImage(target, image);
            painter->setClipping(false);
        }
        const int kind = index.data(assetKindRole).toInt();
        if (kind == 2) {
            const QColor badgeBackground = mixColor(text, base, 0.15);
            const QColor badgeText = mixColor(base, text, 0.05);
            painter->setPen(Qt::NoPen);
            painter->setBrush(QColor(badgeBackground.red(), badgeBackground.green(),
                                     badgeBackground.blue(), 215));
            painter->drawRoundedRect(QRectF(thumb.left() + 5, thumb.top() + 5, 34, 18), 4, 4);
            painter->setPen(badgeText);
            QFont badge = option.font;
            badge.setPixelSize(10);
            painter->setFont(badge);
            painter->drawText(QRectF(thumb.left() + 5, thumb.top() + 5, 34, 18),
                              Qt::AlignCenter, QObject::tr("图片"));
        }
        QFont title = option.font;
        title.setBold(true);
        title.setPixelSize(13);
        painter->setFont(title);
        painter->setPen(text);
        const double textLeft = thumb.right() + 9;
        const double textWidth = std::max(10.0, card.right() - textLeft - 8);
        const QString name = painter->fontMetrics().elidedText(
            index.data(Qt::DisplayRole).toString(), Qt::ElideMiddle, int(textWidth));
        painter->drawText(QRectF(textLeft, card.top() + 12, textWidth, 20),
                          Qt::AlignLeft | Qt::AlignVCenter, name);
        QFont meta = option.font;
        meta.setPixelSize(11);
        painter->setFont(meta);
        painter->setPen(muted);
        painter->drawText(QRectF(textLeft, card.top() + 33, textWidth, 18),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          painter->fontMetrics().elidedText(
                              index.data(assetMetaRole).toString(), Qt::ElideRight, int(textWidth)));
        painter->drawText(QRectF(textLeft, card.top() + 51, textWidth, 16),
                          Qt::AlignLeft | Qt::AlignVCenter,
                          painter->fontMetrics().elidedText(
                              index.data(Qt::UserRole).toString(), Qt::ElideMiddle, int(textWidth)));
        painter->restore();
    }
};


class Timeline final : public QWidget {
    friend class Library;

public:
    enum class Tool { Select, Scissors };

    explicit Timeline(Project& project, QWidget* parent = nullptr)
        : QWidget(parent), project(project)
    {
        setAcceptDrops(true);
        setMouseTracking(true);
        setFixedHeight(top + rowHeight * 2);
        setFocusPolicy(Qt::StrongFocus);
        setToolTip(tr("右键轨道头可添加、重命名、移动或删除轨道；双击轨道头可重命名"));
        edgeTimer = new QTimer(this);
        edgeTimer->setInterval(30);
        connect(edgeTimer, &QTimer::timeout, this, [this] { autoEdgeScroll(); });
    }

    Project& project;
    qint64 position{0};
    qint64 rangeBegin{-1};
    qint64 rangeEnd{-1};
    int selectedEffect{-1};
    QSet<int> selectedClips;
    double pixelsPerSecond{86};
    int keyframeLaneHeight{0};
    QScrollArea* scroll{nullptr};
    QSlider* zoomSlider{nullptr};
    int activeVideoTrack{0};
    int activeTrack{0};
    Tool tool{Tool::Select};
    qint64 cutPreview{-1};
    int lastScroll{0};
    std::function<void(qint64)> seek;
    std::function<void()> stopPlayback;
    std::function<void(QString, qint64, int)> addMedia;
    std::function<qint64(const QString&)> mediaLength;
    std::function<bool(EffectKind, qint64, int)> addEffect;
    std::function<bool(const QVector<Effect>&)> addEffects;
    std::function<void(int)> editEffect;
    std::function<void()> editAnimation;
    std::function<void()> showKeyframeLane;
    std::function<void()> changed;
    std::function<void()> removeSelection;
    std::function<void(qint64, int)> cutAt;
    std::function<void(int)> editClip;
    std::function<void()> finishTrim;

    int videoCount() const { return int(project.videoTracks.size()); }
    int totalRows() const { return videoCount() + int(project.tracks.size()); }
    bool isVideoRow(int row) const { return row >= 0 && row < videoCount(); }
    bool isEffectRow(int row) const { return row >= videoCount() && row < totalRows(); }
    int effectTrackAtRow(int row) const { return row - videoCount(); }
    int effectRow(int track) const { return videoCount() + track; }

    struct DropPreview {
        bool visible{false};
        bool effect{false};
        int kind{0};
        QString path;
        qint64 start{0};
        qint64 length{0};
        int track{0};
        QString title;
        QVector<Effect> effects;
    };

    struct DropRequest {
        int kind{-1}; // -1 indicates a media drop
        QString path;
        qint64 time{0};
        qint64 mediaLength{0};
        int row{-1};
        int clipIndex{-1};
        quint64 clipId{0};
        int preferredTrack{-1};
    };

    struct DropOptions {
        int track{-1};
        qint64 mediaLength{-1};
        bool automatic{true};
        qint64 effectLength{1000};
        std::optional<AutoZoomSettings> zoom;
    };

    std::function<void(const DropRequest&)> configureDrop;

    void showConfigureDropPreview(DropPreview draft)
    {
        const bool wasVisible = dropPreview.visible;
        const qint64 oldEnd = previewEnd();
        dropPreview = std::move(draft);
        if (wasVisible != dropPreview.visible || oldEnd != previewEnd()) {
            updateGeometryForDuration();
        } else {
            update();
        }
    }

    void setTool(Tool value)
    {
        if (tool == value) {
            return;
        }
        tool = value;
        cutting = false;
        cutPreview = -1;
        scrub = false;
        draggedClip = -1;
        draggingClip = false;
        draggingEffect = false;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        hoverEffect = -1;
        hoverClip = -1;
        hoverEdge = 0;
        unsetCursor();
        update();
    }

    bool isScrubbing() const { return scrub; }
    bool isDragging() const { return draggingClip || draggingEffect; }

    void resetHover()
    {
        hoverEffect = -1;
        hoverClip = -1;
        hoverEdge = 0;
        update();
    }

    int x(qint64 time) const
    {
        const qint64 pixels = gutter + qRound64(time * pixelsPerSecond / 1000.0);
        return int(std::clamp<qint64>(pixels, 0, 20'000'000));
    }

    qint64 timeAt(double point) const
    {
        return std::max<qint64>(0, qRound64((point - gutter) * 1000.0 / pixelsPerSecond));
    }

    int clipAt(qint64 time) const
    {
        return project.clipIndexAt(time);
    }

    void addTrack()
    {
        int number = int(project.tracks.size()) + 1;
        QString name;
        do {
            name = tr("效果 %1").arg(number++);
        } while (project.tracks.contains(name));
        project.tracks.append(name);
        activeTrack = int(project.tracks.size()) - 1;
        changed();
        if (scroll) {
            scroll->ensureVisible(headerOffset() + gutter, top + effectRow(activeTrack) * rowHeight,
                                  0, rowHeight);
        }
    }

    void addVideoTrack()
    {
        int number = int(project.videoTracks.size()) + 1;
        QString name;
        do {
            name = tr("视频 %1").arg(number++);
        } while (project.videoTracks.contains(name));
        project.videoTracks.append(name);
        activeVideoTrack = int(project.videoTracks.size()) - 1;
        changed();
        if (scroll) {
            scroll->ensureVisible(headerOffset() + gutter, top + activeVideoTrack * rowHeight,
                                  0, rowHeight);
        }
    }

    void renameVideoTrack(int track)
    {
        if (track < 0 || track >= project.videoTracks.size()) {
            return;
        }
        bool accepted = false;
        const QString name = QInputDialog::getText(this, tr("重命名视频轨道"),
            tr("名称"), QLineEdit::Normal, project.videoTracks[track], &accepted).trimmed();
        if (accepted && !name.isEmpty()) {
            project.videoTracks[track] = name;
            changed();
        }
    }

    void removeVideoTrack(int track)
    {
        if (track < 0 || track >= project.videoTracks.size() || project.videoTracks.size() <= 1) {
            return;
        }
        const auto count = std::count_if(project.clips.begin(), project.clips.end(),
            [track](const Clip& clip) { return clip.track == track; });
        if (count > 0) {
            const auto answer = QMessageBox::question(this, tr("删除视频轨道"),
                tr("轨道“%1”上有 %2 个片段，删除轨道会一并删除这些片段。")
                    .arg(project.videoTracks[track]).arg(count),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) {
                return;
            }
        }
        for (int i = project.clips.size() - 1; i >= 0; --i) {
            if (project.clips[i].track == track) {
                project.clips.removeAt(i);
            } else if (project.clips[i].track > track) {
                --project.clips[i].track;
            }
        }
        project.videoTracks.removeAt(track);
        selectedClips.clear();
        if (track < activeVideoTrack) {
            --activeVideoTrack;
        } else if (track == activeVideoTrack) {
            activeVideoTrack = std::min(track, int(project.videoTracks.size()) - 1);
        }
        activeVideoTrack = std::clamp(activeVideoTrack, 0,
                                      int(project.videoTracks.size()) - 1);
        resetHover();
        if (finishTrim) {
            finishTrim();
        }
        changed();
    }

    void moveVideoTrack(int from, int to)
    {
        if (from < 0 || to < 0 || from >= project.videoTracks.size()
            || to >= project.videoTracks.size() || from == to) {
            return;
        }
        project.videoTracks.swapItemsAt(from, to);
        for (auto& clip : project.clips) {
            if (clip.track == from) {
                clip.track = to;
            } else if (clip.track == to) {
                clip.track = from;
            }
        }
        activeVideoTrack = to;
        resetHover();
        changed();
    }

    void renameTrack(int track)
    {
        if (track < 0 || track >= project.tracks.size()) {
            return;
        }
        bool accepted = false;
        const QString name = QInputDialog::getText(this, tr("重命名轨道"),
            tr("名称"), QLineEdit::Normal, project.tracks[track], &accepted).trimmed();
        if (accepted && !name.isEmpty()) {
            project.tracks[track] = name;
            changed();
        }
    }

    void removeTrack(int track)
    {
        if (track < 0 || track >= project.tracks.size() || project.tracks.size() <= 1) {
            return;
        }
        const QList<Effect> effects = std::as_const(project.effects);
        const auto count = std::count_if(effects.begin(), effects.end(),
            [track](const Effect& effect) { return effect.track == track; });
        if (count > 0) {
            const auto answer = QMessageBox::question(this, tr("删除轨道"),
                tr("轨道“%1”上有 %2 个效果，删除轨道会一并删除这些效果。").arg(project.tracks[track]).arg(count),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) {
                return;
            }
        }
        for (int i = project.effects.size() - 1; i >= 0; --i) {
            if (project.effects[i].track == track) {
                project.effects.removeAt(i);
            } else if (project.effects[i].track > track) {
                --project.effects[i].track;
            }
        }
        project.tracks.removeAt(track);
        selectedEffect = -1;
        if (track < activeTrack) {
            --activeTrack;
        } else if (track == activeTrack) {
            activeTrack = std::min(track, int(project.tracks.size()) - 1);
        }
        activeTrack = std::clamp(activeTrack, 0, int(project.tracks.size()) - 1);
        resetHover();
        changed();
    }

    void setZoom(int value, double anchorContentX)
    {
        if (value == pixelsPerSecond) {
            if (zoomSlider && zoomSlider->value() != value) {
                const QSignalBlocker blocker(zoomSlider);
                zoomSlider->setValue(value);
            }
            return;
        }
        const int generation = ++zoomGeneration;
        qint64 anchor = 0;
        double viewportX = 0;
        if (scroll) {
            const double clampedX = std::max(anchorContentX, double(headerOffset() + gutter));
            anchor = timeAt(clampedX);
            viewportX = x(anchor) - headerOffset();
        }
        pixelsPerSecond = value;
        updateGeometryForDuration();
        if (scroll) {
            auto* bar = scroll->horizontalScrollBar();
            bar->setValue(qRound(x(anchor) - viewportX));
            // The scroll area updates its scrollbar range on the next layout pass; restore the
            // intended offset then so zooming keeps the time under the cursor fixed. The
            // generation check makes rapid wheel/slider zooms keep only the latest anchor.
            QTimer::singleShot(0, this, [this, anchor, viewportX, generation] {
                if (!scroll || generation != zoomGeneration) {
                    return;
                }
                scroll->horizontalScrollBar()->setValue(qRound(x(anchor) - viewportX));
            });
        }
        if (zoomSlider && zoomSlider->value() != value) {
            const QSignalBlocker blocker(zoomSlider);
            zoomSlider->setValue(value);
        }
    }

    qint64 previewEnd() const
    {
        if (!dropPreview.visible) {
            return 0;
        }
        qint64 end = dropPreview.start + dropPreview.length;
        for (const auto& effect : dropPreview.effects) {
            end = std::max(end, effect.start + effect.length);
        }
        return end;
    }

    qint64 contentDuration() const
    {
        qint64 duration = project.duration();
        if (dropPreview.visible) {
            duration = std::max(duration, previewEnd());
        }
        return std::min<qint64>(duration, 24 * 3600000);
    }

    void updateGeometryForDuration()
    {
        const qint64 duration = contentDuration();
        const qint64 content = qint64(gutter) + qRound64(duration * pixelsPerSecond / 1000.0) + 80;
        setMinimumWidth(int(std::clamp<qint64>(std::max<qint64>(680, content), 680, 20'000'000)));
        setFixedHeight(top + rowHeight * totalRows());
        if (scroll) {
            const int bar = scroll->horizontalScrollBar()->sizeHint().height();
            const int desired = height() + bar + 2;
            const int available = std::max(keyframeLaneHeight ? 90 : 140,
                                           scroll->window()->height() - 340 - keyframeLaneHeight);
            scroll->setFixedHeight(std::min(desired, available));
        }
        update();
    }

    qint64 tickStep() const
    {
        static constexpr qint64 steps[] = {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 15000,
                                           30000, 60000, 120000, 300000, 600000, 1800000, 3600000,
                                           7200000, 21600000, 86400000};
        for (const qint64 step : steps) {
            if (step * pixelsPerSecond / 1000.0 >= 80.0) {
                return step;
            }
        }
        return 86400000;
    }

    QString tickLabel(qint64 time, qint64 step) const
    {
        const QString text = clockText(time);
        if (step >= 1000) {
            return text.left(5);
        }
        if (step >= 100) {
            return text.left(7);
        }
        if (step >= 50) {
            return text.left(8);
        }
        return text;
    }

protected:
    void paintEvent(QPaintEvent* event) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QPalette& pal = palette();
        const QColor base = pal.color(QPalette::Base);
        const QColor text = pal.color(QPalette::Text);
        const QColor highlight = pal.color(QPalette::Highlight);
        const QColor rowEven = base;
        const QColor rowOdd = mixColor(base, text, 0.035);
        const QColor gridMinor = mixColor(base, text, 0.12);
        const QColor gridMajor = mixColor(base, text, 0.22);
        const QColor tickText = mixColor(text, base, 0.10);
        const QColor headerBase = mixColor(base, text, 0.06);
        const QColor headerActive = mixColor(base, highlight, 0.28);
        const QColor videoBlock = mixColor(highlight, QColor(Qt::black), 0.36);
        const QColor labelBackground = mixColor(base, text, 0.90);
        const QColor labelText = mixColor(base, text, 0.04);
        const QColor previewOutline = mixColor(base, text, 0.78);
        p.fillRect(event->rect(), base);
        QStringList labels = project.videoTracks + project.tracks;
        const int contentBottom = top + rowHeight * labels.size();
        for (int row = 0; row < labels.size(); ++row) {
            const int y = top + row * rowHeight;
            p.fillRect(QRect(gutter, y, width() - gutter, rowHeight - 1),
                       row % 2 ? rowOdd : rowEven);
        }
        const qint64 step = tickStep();
        const qint64 minor = step / 5;
        const qint64 duration = contentDuration();
        const int visibleLeft = std::max(event->rect().left(), headerOffset() + gutter);
        const int visibleRight = std::min(event->rect().right(), x(duration));
        if (minor >= 20 && minor * pixelsPerSecond / 1000.0 >= 8.0) {
            p.setPen(gridMinor);
            for (qint64 t = timeAt(visibleLeft) / minor * minor; x(t) <= visibleRight; t += minor) {
                p.drawLine(x(t), top, x(t), contentBottom);
            }
        }
        for (qint64 t = timeAt(visibleLeft) / step * step; x(t) <= visibleRight; t += step) {
            p.setPen(gridMajor);
            p.drawLine(x(t), top - 6, x(t), contentBottom);
            p.setPen(tickText);
            p.drawText(x(t) + 4, 17, tickLabel(t, step));
        }
        if (rangeBegin >= 0 && rangeEnd > rangeBegin) {
            QColor selection = highlight;
            selection.setAlpha(60);
            p.fillRect(QRect(x(rangeBegin), top, x(rangeEnd) - x(rangeBegin), contentBottom - top),
                       selection);
        }
        const auto block = [&](QRect rect, const QString& title, QColor color, bool selected,
                               bool hovered, int edge) {
            if (hovered) {
                color = color.lighter(selected ? 125 : 155);
            }
            const QColor outline = selected ? highlight
                : hovered ? mixColor(color, highlight, 0.65) : color.lighter(135);
            p.setPen(QPen(outline, selected || hovered ? 2 : 1));
            p.setBrush(color);
            p.drawRoundedRect(rect.adjusted(1, 2, -1, -2), 5, 5);
            const QRect body = rect.adjusted(2, 4, -2, -4);
            if (hovered || selected) {
                const bool wide = body.width() >= 18;
                for (int side : {-1, 1}) {
                    const bool active = hovered && edge == side;
                    const int thickness = wide ? (active ? 7 : 4) : (active ? 3 : 1);
                    const int xPos = side < 0 ? rect.left() + 2
                                              : rect.right() - 2 - thickness + 1;
                    const QRectF grip(xPos, rect.top() + 6, thickness, rect.height() - 12);
                    p.setPen(active ? QPen(pal.highlightedText().color(), 1) : Qt::NoPen);
                    p.setBrush(active ? highlight : mixColor(highlight, pal.highlightedText().color(), 0.65));
                    p.drawRoundedRect(grip, 2, 2);
                }
                if (hovered && edge != 0 && wide) {
                    const int arrowX = edge < 0 ? body.left() + 12 : body.right() - 12;
                    const int direction = edge < 0 ? 1 : -1;
                    p.setPen(QPen(QColor("#ffffff"), 2));
                    p.drawLine(arrowX, body.center().y(), arrowX + direction * 6, body.center().y());
                    p.drawLine(arrowX + direction * 2, body.center().y() - 4,
                               arrowX + direction * 6, body.center().y());
                    p.drawLine(arrowX + direction * 2, body.center().y() + 4,
                               arrowX + direction * 6, body.center().y());
                }
            }
            if (body.width() > 18) {
                p.setPen(QColor("#ffffff"));
                p.drawText(rect.adjusted(10, 0, -8, 0), Qt::AlignVCenter,
                           p.fontMetrics().elidedText(title, Qt::ElideRight, rect.width() - 19));
            }
        };
        for (int i = 0; i < project.clips.size(); ++i) {
            const auto& clip = project.clips.at(i);
            const QString title = clip.slices.size() == 1
                ? QFileInfo(clip.slices.front().asset.path).fileName()
                : tr("合并素材 · %1 段").arg(clip.slices.size());
            const bool hovered = hoverClip == i;
            const int clipRow = clip.track;
            block(blockRect(clip.start, clip.length(), clipRow),
                  title, videoBlock, selectedClips.contains(i), hovered,
                  hovered ? hoverEdge : 0);
            qint64 sliceStart = clip.start;
            for (const auto& slice : clip.slices) {
                const auto marker = [&](qint64 ms, const QColor& color, int y) {
                    if (ms >= slice.in && ms < slice.in + slice.length) {
                        p.fillRect(x(sliceStart + ms - slice.in), y, 2, 7, color);
                    }
                };
                const int markerY = top + clipRow * rowHeight;
                for (const auto& click : slice.asset.clicks) {
                    marker(click.time, QColor("#efbd69"), markerY + rowHeight - 19);
                }
                for (const auto& key : slice.asset.keys) {
                    marker(key.time, QColor("#72dbb2"), markerY + rowHeight - 10);
                }
                sliceStart += slice.length;
            }
        }

        for (int i = 0; i < project.effects.size(); ++i) {
            const auto& effect = project.effects.at(i);
            const int row = effectRow(effect.track);
            const bool hovered = hoverEffect == i;
            block(blockRect(effect.start, effect.length, row),
                  effectName(effect.kind), effectColor(effect.kind), selectedEffect == i, hovered,
                  hovered ? hoverEdge : 0);
            if (selectedEffect == i) {
                const auto bounds = blockRect(effect.start, effect.length, row);
                p.save();
                p.setClipRect(bounds, Qt::IntersectClip);
                p.setPen(QPen(effectColor(effect.kind), 1));
                p.setBrush(Qt::white);
                QSet<int> columns;
                for (const auto& channel : effect.channels) {
                    for (const auto& key : channel) {
                        if (key.time >= 0 && key.time < effect.length) {
                            columns.insert(x(effect.start + key.time));
                        }
                    }
                }
                for (const int column : columns) {
                    const QPointF mark(column, bounds.bottom() - 7);
                    p.drawPolygon(QPolygonF{mark + QPointF(0, -4), mark + QPointF(4, 0),
                                            mark + QPointF(0, 4), mark + QPointF(-4, 0)});
                }
                p.restore();
            }
        }
        if (dropPreview.visible) {
            const auto drawPreview = [&](const Effect& effect) {
                const bool newTrack = effect.track >= project.tracks.size();
                int row = effectRow(effect.track);
                if (newTrack) {
                    // 预览时不为新轨道改变布局高度，暂画在最后一条已有轨道上。
                    row = effectRow(std::max(0, int(project.tracks.size()) - 1));
                }
                if (row < 0) {
                    return;
                }
                p.save();
                p.setOpacity(newTrack ? 0.42 : 0.62);
                block(blockRect(effect.start, effect.length, row),
                      (newTrack ? tr("新轨道 · ") : QString()) + effectName(effect.kind)
                          + QStringLiteral(" · 放置预览"),
                      effectColor(effect.kind), false, false, 0);
                p.restore();
                p.setBrush(Qt::NoBrush);
                QPen previewPen(previewOutline, 2, Qt::DashLine);
                previewPen.setDashPattern({6, 4});
                p.setPen(previewPen);
                p.drawRoundedRect(blockRect(effect.start, effect.length, row)
                                      .adjusted(1, 2, -1, -2), 5, 5);
            };
            if (dropPreview.effect && !dropPreview.effects.isEmpty()) {
                for (const auto& effect : dropPreview.effects) {
                    drawPreview(effect);
                }
            } else {
                const int row = dropPreviewRow();
                if (row >= 0) {
                    p.save();
                    p.setOpacity(0.62);
                    block(blockRect(dropPreview.start, dropPreview.length, row),
                          dropPreview.title, videoBlock, false, false, 0);
                    p.restore();
                    p.setBrush(Qt::NoBrush);
                    QPen previewPen(previewOutline, 2, Qt::DashLine);
                    previewPen.setDashPattern({6, 4});
                    p.setPen(previewPen);
                    p.drawRoundedRect(blockRect(dropPreview.start, dropPreview.length, row)
                                          .adjusted(1, 2, -1, -2), 5, 5);
                }
            }
        }
        const int header = headerOffset();
        p.fillRect(QRect(header, 0, gutter, contentBottom), headerBase);
        for (int row = 0; row < labels.size(); ++row) {
            const int y = top + row * rowHeight;
            const bool active = (isVideoRow(row) && row == activeVideoTrack)
                || (isEffectRow(row) && effectTrackAtRow(row) == activeTrack);
            if (active) {
                p.fillRect(QRect(header, y, gutter, rowHeight - 1), headerActive);
            }
            p.setPen(text);
            const QString label = active ? QStringLiteral("▶ ") + labels[row] : labels[row];
            p.drawText(QRect(header + 10, y, gutter - 16, rowHeight), Qt::AlignVCenter,
                       p.fontMetrics().elidedText(label, Qt::ElideRight, gutter - 16));
        }
        p.save();
        p.setClipRect(QRect(header + gutter, 0, std::max(0, width() - header - gutter), height()));
        p.setPen(QPen(highlight, 2));
        p.drawLine(x(position), 0, x(position), contentBottom);
        p.fillRect(x(position) - 4, 0, 9, 7, highlight);
        p.restore();
        if (tool == Tool::Scissors && cutPreview >= 0) {
            const int cutX = x(cutPreview);
            QColor glowColor = highlight;
            glowColor.setAlpha(55);
            const QPen glow(glowColor, 8);
            p.setPen(glow);
            p.drawLine(cutX, top, cutX, contentBottom);
            QPen cutPen(highlight, 2, Qt::DashLine);
            cutPen.setDashPattern({6, 4});
            p.setPen(cutPen);
            p.drawLine(cutX, top, cutX, contentBottom);
            p.setPen(Qt::NoPen);
            p.setBrush(highlight);
            QPolygonF marker;
            marker << QPointF(cutX - 6, 0) << QPointF(cutX + 6, 0) << QPointF(cutX, 10);
            p.drawPolygon(marker);
            const QString label = clockText(cutPreview);
            const int labelWidth = p.fontMetrics().horizontalAdvance(label) + 12;
            int labelLeft = cutX + 9;
            if (labelLeft + labelWidth > width()) {
                labelLeft = cutX - 9 - labelWidth;
            }
            const QRect labelRect(std::max(0, labelLeft), top + 2, labelWidth, 20);
            p.setPen(Qt::NoPen);
            p.setBrush(labelBackground);
            p.drawRoundedRect(labelRect, 3, 3);
            p.setPen(labelText);
            p.drawText(labelRect, Qt::AlignCenter, label);
        }
        const auto rangeLabel = [&](qint64 start, qint64 length, int y, const QColor& accent) {
            if (length <= 0) {
                return;
            }
            const QString text = clockText(start) + QStringLiteral(" – ") + clockText(start + length);
            const int labelWidth = p.fontMetrics().horizontalAdvance(text) + 12;
            const int minLeft = header + gutter + 2;
            const int left = std::clamp(x(start) + 4, minLeft,
                                        std::max(minLeft, width() - labelWidth - 2));
            const QRect labelBox(left, std::max(1, y), labelWidth, 18);
            p.setPen(QPen(accent, 1));
            p.setBrush(labelBackground);
            p.drawRoundedRect(labelBox, 3, 3);
            p.setPen(labelText);
            p.drawText(labelBox, Qt::AlignCenter, text);
        };
        if (draggedClip >= 0 && moved && draggedClip < project.clips.size()) {
            const auto& clip = project.clips.at(draggedClip);
            rangeLabel(clip.start, clip.length(), top + clip.track * rowHeight + 2, highlight);
        }
        if (draggingEffect && selectedEffect >= 0 && selectedEffect < project.effects.size()) {
            const auto& effect = project.effects.at(selectedEffect);
            rangeLabel(effect.start, effect.length,
                       top + effectRow(effect.track) * rowHeight + 2, highlight);
        }
        if (rangeBegin >= 0 && rangeEnd > rangeBegin) {
            rangeLabel(rangeBegin, rangeEnd - rangeBegin, top + 2, highlight);
        }
    }

    void wheelEvent(QWheelEvent* event) override
    {
        if (!scroll || !zoomSlider) {
            QWidget::wheelEvent(event);
            return;
        }
        auto* horizontal = scroll->horizontalScrollBar();
        auto* vertical = scroll->verticalScrollBar();
        const QPoint delta = event->pixelDelta().isNull() ? event->angleDelta() : event->pixelDelta();
        const int amount = delta.y() != 0 ? delta.y() : delta.x();
        if (event->modifiers() & Qt::ControlModifier) {
            const double multiplier = std::pow(1.20, amount / 120.0);
            const int value = std::clamp(qRound(zoomSlider->value() * multiplier),
                                         zoomSlider->minimum(), zoomSlider->maximum());
            setZoom(value, event->position().x());
        } else if (event->modifiers() & Qt::ShiftModifier || delta.x() != 0 || vertical->maximum() == 0) {
            horizontal->setValue(horizontal->value() - amount);
        } else {
            vertical->setValue(vertical->value() - amount);
        }
        event->accept();
    }

    void dragEnterEvent(QDragEnterEvent* event) override
    {
        const auto* mime = event->mimeData();
        dragActive = false;
        dragEffect = false;
        dragKind = -1;
        dragPath.clear();
        dragLength = 0;
        dragConfigure = mime->hasFormat(configureDropMime);
        if (mime->hasFormat(effectMime)) {
            bool parsed = false;
            dragKind = mime->data(effectMime).toInt(&parsed);
            dragEffect = true;
            dragActive = parsed && validEffectKind(dragKind);
        } else if (mime->hasFormat(assetMime)) {
            dragPath = QString::fromUtf8(mime->data(assetMime));
            dragLength = mediaLength ? mediaLength(dragPath) : 0;
            dragActive = true;
        }
        if (dragActive) {
            updateDropPreview(event->position());
            event->acceptProposedAction();
        } else {
            event->ignore();
        }
    }

    void dragMoveEvent(QDragMoveEvent* event) override
    {
        if (!dragActive) {
            event->ignore();
            return;
        }
        updateEdgeScroll(event->position());
        if (updateDropPreview(event->position())) {
            event->acceptProposedAction();
        } else {
            event->ignore();
        }
        update();
    }

    void dragLeaveEvent(QDragLeaveEvent* event) override
    {
        clearDropPreview();
        QWidget::dragLeaveEvent(event);
    }

    void dropEvent(QDropEvent* event) override
    {
        const auto request = dropRequestAt(event->position());
        if (!request || !computeDropPreview(event->position())) {
            clearDropPreview();
            event->ignore();
            return;
        }
        if (dragConfigure) {
            clearDropPreview();
            if (!configureDrop) {
                event->ignore();
                return;
            }
            event->acceptProposedAction();
            // Finish the gesture before entering a modal dialog.
            QTimer::singleShot(0, this, [this, request = *request] { configureDrop(request); });
            return;
        }
        bool accepted = false;
        if (dropPreview.effect) {
            const auto kind = static_cast<EffectKind>(dropPreview.kind);
            if (!dropPreview.effects.isEmpty()) {
                accepted = addEffects && addEffects(dropPreview.effects);
            } else {
                accepted = addEffect && addEffect(kind, dropPreview.start, dropPreview.track);
            }
        } else {
            if (addMedia) {
                addMedia(dropPreview.path, dropPreview.start, dropPreview.track);
            }
            accepted = true;
        }
        clearDropPreview();
        if (accepted) {
            event->acceptProposedAction();
        } else {
            event->ignore();
        }
    }

    void contextMenuEvent(QContextMenuEvent* event) override
    {
        const QPoint point = event->pos();
        const int row = rowAt(point);
        const int index = effectAt(point);
        QMenu menu(this);
        const qint64 at = timeAt(point.x());
        if (index >= 0) {
            selectedClips.clear();
            selectedEffect = index;
            activeTrack = project.effects.at(index).track;
            resetHover();
            if (changed) {
                changed();
            }
            update();
            menu.addAction(tr("在此剪开"), this, [this, at, row] { cutAt(at, row); });
            menu.addAction(tr("编辑效果…"), this, [this, index] { editEffect(index); });
            menu.addAction(tr("展开关键帧行"), this, [this] { showKeyframeLane(); });
            menu.addAction(tr("曲线编辑器"), this, [this] { editAnimation(); });
            if (followsMouse(project.effects.at(index).kind)) {
                menu.addAction(trackingEnabled(project.effects.at(index)) ? tr("取消跟随鼠标") : tr("跟随鼠标"),
                               this, [this, index] {
                    if (index < 0 || index >= project.effects.size()) {
                        return;
                    }
                    const auto& source = project.effects.at(index);
                    auto effect = source;
                    if (isCameraEffect(effect.kind) && trackingEnabled(effect)) {
                        effect.manualFocus = cameraFocus(project, source,
                            std::clamp(position, effect.start, effect.start + effect.length - 1));
                    }
                    setTrackingEnabled(effect, !trackingEnabled(effect));
                    project.effects[index] = effect;
                    if (changed) {
                        changed();
                    }
                    update();
                });
            }
            if (index >= 0 && index < project.effects.size()) {
                auto* enterAction = menu.addAction(tr("开始动画"));
                enterAction->setCheckable(true);
                enterAction->setChecked(project.effects.at(index).enterAnimation);
                QObject::connect(enterAction, &QAction::triggered, this, [this, index](bool checked) {
                    if (index < 0 || index >= project.effects.size()) {
                        return;
                    }
                    project.effects[index].enterAnimation = checked;
                    if (changed) {
                        changed();
                    }
                    update();
                });
                auto* exitAction = menu.addAction(tr("退出动画"));
                exitAction->setCheckable(true);
                exitAction->setChecked(project.effects.at(index).exitAnimation);
                QObject::connect(exitAction, &QAction::triggered, this, [this, index](bool checked) {
                    if (index < 0 || index >= project.effects.size()) {
                        return;
                    }
                    project.effects[index].exitAnimation = checked;
                    if (changed) {
                        changed();
                    }
                    update();
                });
            }
            menu.addAction(tr("删除效果"), this, [this] { removeSelection(); });
        } else if (isVideoRow(row) && point.x() >= headerOffset() + gutter
                   && clipAtPoint(point) >= 0) {
            const int clip = clipAtPoint(point);
            selectedEffect = -1;
            if (!selectedClips.contains(clip)) {
                selectedClips = {clip};
            }
            resetHover();
            if (changed) {
                changed();
            }
            update();
            menu.addAction(tr("在此剪开"), this, [this, at, row] { cutAt(at, row); });
            menu.addAction(tr("编辑素材区间…"), this, [this, clip] { editClip(clip); });
            menu.addAction(tr("删除选中"), this, [this] { removeSelection(); });
        } else {
            menu.addAction(tr("添加视频轨道"), this, [this] { addVideoTrack(); });
            menu.addAction(tr("添加效果轨道"), this, [this] { addTrack(); });
            if (isVideoRow(row)) {
                const int track = row;
                menu.addAction(tr("重命名视频轨道…"), this,
                               [this, track] { renameVideoTrack(track); });
                menu.addAction(tr("上移视频轨道"), this,
                               [this, track] { moveVideoTrack(track, track - 1); })
                    ->setEnabled(track > 0);
                menu.addAction(tr("下移视频轨道"), this,
                               [this, track] { moveVideoTrack(track, track + 1); })
                    ->setEnabled(track + 1 < project.videoTracks.size());
                menu.addAction(tr("删除视频轨道"), this,
                               [this, track] { removeVideoTrack(track); })
                    ->setEnabled(project.videoTracks.size() > 1);
            } else if (isEffectRow(row)) {
                const int track = effectTrackAtRow(row);
                menu.addAction(tr("重命名轨道…"), this, [this, track] { renameTrack(track); });
                menu.addAction(tr("上移轨道"), this, [this, track] { moveTrack(track, track - 1); })
                    ->setEnabled(track > 0);
                menu.addAction(tr("下移轨道"), this, [this, track] { moveTrack(track, track + 1); })
                    ->setEnabled(track + 1 < project.tracks.size());
                menu.addAction(tr("删除轨道"), this, [this, track] { removeTrack(track); })
                    ->setEnabled(project.tracks.size() > 1);
            }
        }
        menu.exec(event->globalPos());
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton) {
            return;
        }
        if (stopPlayback) {
            stopPlayback();
        }
        press = event->position();
        moved = false;
        resizeSide = 0;
        scrub = false;
        draggedClip = -1;
        draggingClip = false;
        draggingEffect = false;
        cutting = false;
        hoverEffect = -1;
        hoverClip = -1;
        hoverEdge = 0;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        const qint64 time = timeAt(press.x());
        const int row = rowAt(press);
        if (press.x() < headerOffset() + gutter) {
            if (isVideoRow(row)) {
                activeVideoTrack = row;
                update();
            } else if (isEffectRow(row)) {
                activeTrack = effectTrackAtRow(row);
                update();
            }
            return;
        }
        if (tool == Tool::Scissors) {
            if (row < 0 || row >= totalRows()) {
                scrub = true;
                seek(time);
                update();
                return;
            }
            cutting = true;
            cutPreview = time;
            setCursor(Qt::CrossCursor);
            update();
            return;
        }
        if (row < 0) {
            scrub = true;
            seek(time);
            update();
            return;
        }
        selectedEffect = -1;
        if (isVideoRow(row)) {
            activeVideoTrack = row;
            const int clip = clipAtPoint(press);
            if (clip < 0) {
                if (!(event->modifiers() & Qt::ControlModifier)) {
                    selectedClips.clear();
                }
                scrub = true;
                seek(time);
                update();
                return;
            }
            if (event->modifiers() & Qt::ControlModifier) {
                if (selectedClips.contains(clip)) {
                    selectedClips.remove(clip);
                } else {
                    selectedClips.insert(clip);
                }
            } else {
                selectedClips.clear();
                selectedClips.insert(clip);
            }
            if (selectedClips.contains(clip)) {
                draggedClip = clip;
                draggingClip = true;
                originalClip = project.clips.at(clip);
                resizeSide = edgeAt(press.x(), originalClip.start, originalClip.length());
            }
            if (changed) {
                changed();
            }
            update();
            return;
        } else if (isEffectRow(row)) {
            selectedClips.clear();
            activeTrack = effectTrackAtRow(row);
            selectedEffect = effectAt(press);
            if (selectedEffect >= 0) {
                original = project.effects.at(selectedEffect);
                resizeSide = edgeAt(press.x(), original.start, original.length);
                draggingEffect = true;
                if (changed) {
                    changed();
                }
                update();
                return;
            }
            scrub = true;
        } else {
            selectedClips.clear();
            scrub = true;
        }
        seek(time);
        update();
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        const auto point = event->position();
        if (!(event->buttons() & Qt::LeftButton)) {
            updateHover(point);
            return;
        }
        if (scrub) {
            updateEdgeScroll(point);
            seek(timeAt(point.x()));
            return;
        }
        if (tool == Tool::Scissors) {
            if (cutting) {
                updateEdgeScroll(point);
                const int row = rowAt(point);
                if (point.x() >= headerOffset() + gutter && row >= 0
                    && row < totalRows()) {
                    cutPreview = timeAt(point.x());
                    update();
                }
            }
            return;
        }
        if (!draggingClip && !draggingEffect) {
            return;
        }
        updateEdgeScroll(point);
        dragTo(point);
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (tool == Tool::Scissors && cutting) {
            cutting = false;
            const int row = rowAt(event->position());
            if (cutPreview >= 0 && row >= 0 && row < totalRows()) {
                cutAt(cutPreview, row);
            }
            if (edgeTimer) {
                edgeTimer->stop();
            }
            updateHover(event->position());
            return;
        }
        if (draggedClip >= 0 && moved) {
            finishTrim();
            seek(position);
        }
        draggedClip = -1;
        draggingClip = false;
        draggingEffect = false;
        scrub = false;
        resizeSide = 0;
        moved = false;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        updateHover(event->position());
        if (changed) {
            changed();
        }
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (tool == Tool::Scissors) {
            return;
        }
        const int effect = effectAt(event->position());
        if (effect >= 0) {
            editEffect(effect);
        } else if (event->position().x() < headerOffset() + gutter) {
            const int row = rowAt(event->position());
            if (isVideoRow(row)) {
                renameVideoTrack(row);
            } else if (isEffectRow(row)) {
                renameTrack(effectTrackAtRow(row));
            }
        } else if (isVideoRow(rowAt(event->position()))) {
            const int clip = clipAtPoint(event->position());
            if (clip >= 0) {
                editClip(clip);
            }
        }
    }

    void leaveEvent(QEvent* event) override
    {
        cutting = false;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        if (hoverEffect >= 0 || hoverClip >= 0 || cutPreview >= 0) {
            hoverEffect = -1;
            hoverClip = -1;
            hoverEdge = 0;
            cutPreview = -1;
            update();
        }
        unsetCursor();
        QWidget::leaveEvent(event);
    }

private:
    int headerOffset() const { return scroll ? scroll->horizontalScrollBar()->value() : 0; }

    int rowAt(const QPointF& point) const
    {
        return point.y() < top ? -1 : int((point.y() - top) / rowHeight);
    }

    QRect blockRect(qint64 start, qint64 length, int row) const
    {
        const int left = x(start);
        const int right = std::max(left + 3, x(start + length));
        return QRect(left, top + row * rowHeight, right - left, rowHeight);
    }

    int clipAtPoint(const QPointF& point) const
    {
        const int row = rowAt(point);
        if (point.x() < headerOffset() + gutter || !isVideoRow(row)) {
            return -1;
        }
        for (int i = 0; i < project.clips.size(); ++i) {
            const auto& clip = project.clips.at(i);
            if (clip.track == row
                && blockRect(clip.start, clip.length(), row).contains(point.toPoint())) {
                return i;
            }
        }
        return -1;
    }

    int effectAt(const QPointF& point) const
    {
        if (point.x() < headerOffset() + gutter) {
            return -1;
        }
        const int row = rowAt(point);
        if (!isEffectRow(row)) {
            return -1;
        }
        const int track = effectTrackAtRow(row);
        for (int i = 0; i < project.effects.size(); ++i) {
            const auto& effect = project.effects.at(i);
            if (effect.track == track
                && blockRect(effect.start, effect.length, row).contains(point.toPoint())) {
                return i;
            }
        }
        return -1;
    }

    int edgeAt(double point, qint64 start, qint64 length) const
    {
        const int left = x(start);
        const int right = std::max(left + 3, x(start + length));
        const int width = right - left;
        if (width <= 4) {
            return 0;
        }
        const int edge = std::min(8, std::max(2, width / 4));
        if (width <= edge * 2) {
            return 0;
        }
        return std::abs(point - right) <= edge ? 1
            : std::abs(point - left) <= edge ? -1 : 0;
    }

    void updateHover(const QPointF& point)
    {
        if (tool == Tool::Scissors) {
            qint64 preview = -1;
            const int row = rowAt(point);
            if (point.x() >= headerOffset() + gutter && row >= 0 && row < totalRows()) {
                preview = timeAt(point.x());
            }
            setCursor(preview >= 0 ? Qt::CrossCursor : Qt::ArrowCursor);
            if (cutPreview != preview || hoverEffect != -1 || hoverClip != -1 || hoverEdge != 0) {
                cutPreview = preview;
                hoverEffect = -1;
                hoverClip = -1;
                hoverEdge = 0;
                update();
            }
            return;
        }
        cutPreview = -1;
        const int effect = effectAt(point);
        int clip = -1;
        int edge = 0;
        if (effect >= 0) {
            const auto& item = project.effects.at(effect);
            edge = edgeAt(point.x(), item.start, item.length);
            setCursor(edge ? Qt::SizeHorCursor : Qt::ArrowCursor);
        } else if (isVideoRow(rowAt(point)) && point.x() >= headerOffset() + gutter) {
            clip = clipAtPoint(point);
            if (clip >= 0) {
                const auto& item = project.clips.at(clip);
                edge = edgeAt(point.x(), item.start, item.length());
                setCursor(edge ? Qt::SizeHorCursor : Qt::ArrowCursor);
            } else {
                unsetCursor();
            }
        } else {
            unsetCursor();
        }
        if (hoverEffect != effect || hoverClip != clip || hoverEdge != edge) {
            hoverEffect = effect;
            hoverClip = clip;
            hoverEdge = edge;
            update();
        }
    }

    void dragTo(const QPointF& point)
    {
        const auto delta = qRound64((point.x() - press.x()) * 1000 / pixelsPerSecond);
        if (std::abs(point.x() - press.x()) < 3 && rowAt(point) == rowAt(press) && !moved) {
            return;
        }
        moved = true;
        if (draggingClip && draggedClip >= 0) {
            Clip candidate = originalClip;
            if (resizeSide == -1) {
                const auto length = originalClip.length();
                const auto minLength = std::min<qint64>(100, length);
                const auto extend = std::min(originalClip.slices.front().in, originalClip.start);
                const auto begin = std::clamp(delta, -extend, length - minLength);
                if (begin < 0) {
                    candidate.slices = originalClip.slices;
                    candidate.slices.first().in += begin;
                    candidate.slices.first().length -= begin;
                } else {
                    candidate.slices = section(originalClip, begin, length);
                }
                candidate.start = originalClip.start + begin;
            } else if (resizeSide == 1) {
                const auto length = originalClip.length();
                const auto minLength = std::min<qint64>(100, length);
                const auto last = originalClip.slices.back();
                const auto extend = std::max<qint64>(0, last.asset.length - last.in - last.length);
                const auto end = std::clamp(length + delta, minLength, length + extend);
                if (end > length) {
                    candidate.slices = originalClip.slices;
                    candidate.slices.last().length += end - length;
                } else {
                    candidate.slices = section(originalClip, 0, end);
                }
                candidate.start = originalClip.start;
            } else {
                const int targetRow = rowAt(point);
                const int targetTrack = isVideoRow(targetRow) ? targetRow : originalClip.track;
                qint64 left = 0;
                qint64 right = std::numeric_limits<qint64>::max();
                for (int i = 0; i < project.clips.size(); ++i) {
                    if (i == draggedClip) {
                        continue;
                    }
                    const auto& other = project.clips[i];
                    if (other.track != targetTrack) {
                        continue;
                    }
                    if (other.end() <= originalClip.start) {
                        left = std::max(left, other.end());
                    } else if (other.start >= originalClip.end()) {
                        right = std::min(right, other.start);
                    }
                }
                const qint64 latest = right == std::numeric_limits<qint64>::max()
                    ? std::numeric_limits<qint64>::max() - originalClip.length()
                    : right - originalClip.length();
                candidate.track = targetTrack;
                candidate.start = std::clamp(originalClip.start + delta, left, std::max(left, latest));
            }
            const bool allowed = project.canPlaceClip(candidate, draggedClip);
            setCursor(resizeSide != 0 ? Qt::SizeHorCursor
                                      : allowed ? Qt::ArrowCursor : Qt::ForbiddenCursor);
            if (allowed) {
                project.clips[draggedClip] = candidate;
                activeVideoTrack = candidate.track;
                changed();
            }
            return;
        }
        if (!draggingEffect || selectedEffect < 0 || project.duration() < 100) {
            return;
        }
        Effect candidate = original;
        const qint64 end = original.start + original.length;
        if (resizeSide == 1) {
            // 调整边界时把移动侧限制在相邻效果之间。直接拒绝越界候选会让快速拖到
            // 相邻效果上的指针变成禁止图标，并因像素取整留下无法贴紧的缝隙。
            qint64 maxEnd = project.duration();
            for (int i = 0; i < project.effects.size(); ++i) {
                const auto& other = project.effects.at(i);
                if (i != selectedEffect && other.track == original.track
                    && other.start >= end) {
                    maxEnd = std::min(maxEnd, other.start);
                }
            }
            const qint64 requestedEnd = std::clamp(
                end + delta, original.start + qint64(100),
                std::max(original.start + qint64(100), maxEnd));
            candidate.length = requestedEnd - original.start;
        } else if (resizeSide == -1) {
            qint64 minStart = 0;
            for (int i = 0; i < project.effects.size(); ++i) {
                const auto& other = project.effects.at(i);
                if (i != selectedEffect && other.track == original.track
                    && other.start + other.length <= original.start) {
                    minStart = std::max(minStart, other.start + other.length);
                }
            }
            candidate.start = std::clamp(original.start + delta, minStart, end - 100);
            candidate.length = end - candidate.start;
            rebaseEffectContent(candidate, candidate.start - original.start);
        } else {
            candidate.start = std::clamp(original.start + delta, qint64(0),
                                         project.duration() - original.length);
            candidate.track = effectTrackAtRow(rowAt(point));
        }
        const bool allowed = project.canPlace(candidate, selectedEffect);
        setCursor(resizeSide != 0 ? Qt::SizeHorCursor
                                  : allowed ? Qt::ArrowCursor : Qt::ForbiddenCursor);
        if (allowed) {
            project.effects[selectedEffect] = candidate;
            activeTrack = candidate.track;
            changed();
        }
    }

    void updateEdgeScroll(const QPointF& point)
    {
        if (!scroll || !edgeTimer) {
            return;
        }
        edgePoint = point;
        const double viewportX = point.x() - headerOffset();
        const int width = scroll->viewport()->width();
        if (viewportX < 26 || viewportX > width - 26) {
            if (!edgeTimer->isActive()) {
                edgeTimer->start();
            }
        } else {
            edgeTimer->stop();
        }
    }

    void autoEdgeScroll()
    {
        if (!scroll || !edgeTimer) {
            return;
        }
        auto* bar = scroll->horizontalScrollBar();
        const double viewportX = edgePoint.x() - headerOffset();
        const int width = scroll->viewport()->width();
        const int step = viewportX < 26 ? -28 : viewportX > width - 26 ? 28 : 0;
        if (step == 0) {
            edgeTimer->stop();
            return;
        }
        const int old = bar->value();
        const int value = std::clamp(old + step, bar->minimum(), bar->maximum());
        if (value == old) {
            edgeTimer->stop();
            return;
        }
        bar->setValue(value);
        edgePoint.setX(edgePoint.x() + (value - old));
        if (scrub) {
            seek(timeAt(edgePoint.x()));
        } else if (tool == Tool::Scissors && cutting) {
            const int row = rowAt(edgePoint);
            if (edgePoint.x() >= headerOffset() + gutter && row >= 0
                && row < totalRows()) {
                cutPreview = timeAt(edgePoint.x());
                update();
            }
        } else if (draggingClip || draggingEffect) {
            dragTo(edgePoint);
        } else if (dragActive) {
            updateDropPreview(edgePoint);
            update();
        }
    }

    void moveTrack(int from, int to)
    {
        project.tracks.swapItemsAt(from, to);
        for (auto& effect : project.effects) {
            if (effect.track == from) {
                effect.track = to;
            } else if (effect.track == to) {
                effect.track = from;
            }
        }
        activeTrack = to;
        resetHover();
        changed();
    }

public:
    static constexpr int gutter = 108;
private:
    static constexpr int top = 28;
    static constexpr int rowHeight = 45;
    QPointF press;
    Effect original{EffectKind::Zoom, 0};
    Clip originalClip;
    int resizeSide{0};
    int draggedClip{-1};
    int hoverEffect{-1};
    int hoverClip{-1};
    int hoverEdge{0};
    bool moved{false};
    bool scrub{false};
    bool cutting{false};
    bool draggingClip{false};
    bool draggingEffect{false};
    int zoomGeneration{0};
    QTimer* edgeTimer{nullptr};
    QPointF edgePoint;
    DropPreview dropPreview;
    bool dragActive{false};
    bool dragEffect{false};
    bool dragConfigure{false};
    int dragKind{-1};
    QString dragPath;
    qint64 dragLength{0};
    int dropPreviewRow() const
    {
        return dropPreview.effect ? effectRow(dropPreview.track) : dropPreview.track;
    }
    int placeEffectCandidate(const Effect& base, int preferred,
                             const QVector<Effect>& planned, int& nextNewTrack) const
    {
        const auto fits = [&](int track) {
            if (track < 0 || base.start < 0 || base.length < 100
                || base.start + base.length > project.duration()) {
                return false;
            }
            for (const auto& other : project.effects) {
                if (other.track == track && base.start < other.start + other.length
                    && other.start < base.start + base.length) {
                    return false;
                }
            }
            for (const auto& other : planned) {
                if (other.track == track && base.start < other.start + other.length
                    && other.start < base.start + base.length) {
                    return false;
                }
            }
            return true;
        };
        if (fits(preferred)) {
            return preferred;
        }
        for (int t = 0; t < project.tracks.size(); ++t) {
            if (fits(t)) {
                return t;
            }
        }
        const int chosen = std::max(nextNewTrack, int(project.tracks.size()));
        nextNewTrack = chosen + 1;
        return chosen;
    }
    std::optional<DropRequest> dropRequestAt(const QPointF& point) const
    {
        const int row = rowAt(point);
        if (!dragActive || point.x() < headerOffset() + gutter || row < 0 || row >= totalRows()) {
            return std::nullopt;
        }
        DropRequest request;
        request.row = row;
        request.time = timeAt(point.x());
        if (dragEffect) {
            request.kind = dragKind;
            request.preferredTrack = isEffectRow(row) ? effectTrackAtRow(row) : activeTrack;
            if (isVideoRow(row)) {
                request.clipIndex = clipAtPoint(point);
                if (request.clipIndex < 0) {
                    return std::nullopt;
                }
                request.clipId = project.clips.at(request.clipIndex).settingsId;
            }
        } else {
            request.path = dragPath;
            request.mediaLength = dragLength;
            request.preferredTrack = row;
        }
        return request;
    }

public:
    DropPreview planDrop(const DropRequest& request, const DropOptions& options) const
    {
        DropPreview next;
        const qint64 duration = project.duration();
        const int kind = request.kind;
        const int preferredTrack = options.track < 0 ? request.preferredTrack : options.track;
        if (kind >= 0) {
            if (!validEffectKind(kind) || duration < 100) {
                return next;
            }
            const auto& automatic = options.zoom ? *options.zoom : project.autoZoom;
            QVector<Effect> planned;
            int nextNewTrack = int(project.tracks.size());
            const auto place = [&](qint64 start) {
                const qint64 length = std::min(options.effectLength, duration - start);
                if (length < 100) {
                    return;
                }
                Effect candidate = makeEffect(static_cast<EffectKind>(kind), start, length);
                if (kind == int(EffectKind::Zoom) && options.zoom) {
                    candidate.zoom = automatic.zoom;
                    candidate.animation = automatic.leadMs;
                    candidate.cameraExitMs = automatic.returnMs;
                }
                candidate.track = placeEffectCandidate(candidate, preferredTrack, planned,
                                                       nextNewTrack);
                planned.append(candidate);
            };
            if (request.clipIndex >= 0) {
                if (request.clipIndex >= project.clips.size()) {
                    return next;
                }
                const auto& targetClip = project.clips.at(request.clipIndex);
                if (targetClip.length() < 100 || targetClip.settingsId != request.clipId
                    || targetClip.track != request.row) {
                    return next;
                }
                const qint64 minStart = targetClip.start;
                const qint64 maxStart = std::min<qint64>(duration - 100, targetClip.end() - 100);
                const bool clickBased = kind == int(EffectKind::Zoom)
                    || kind == int(EffectKind::Circle) || kind == int(EffectKind::Mosaic)
                    || kind == int(EffectKind::Flash);
                const bool keyBased = kind == int(EffectKind::Key);
                bool foundZoomClicks = false;
                if (options.automatic && (clickBased || keyBased)) {
                    struct Trigger { Click click; qint64 begin; qint64 end; };
                    QVector<Trigger> events;
                    const auto effectKind = static_cast<EffectKind>(kind);
                    const bool zoom = effectKind == EffectKind::Zoom;
                    const bool flows = effectKind == EffectKind::Zoom || effectKind == EffectKind::Circle;
                    const qint64 lead = zoom ? automatic.leadMs : flows ? 180 : 0;
                    const qint64 minimumZoom = std::clamp(qRound(.3 * (automatic.leadMs + automatic.returnMs)),
                        100, 300);
                    const qint64 tail = zoom ? automatic.holdMs + automatic.returnMs
                                           : flows ? 940 : effectKind == EffectKind::Flash ? 520
                                                : keyBased ? 720 : 1000;
                    qint64 sliceStart = targetClip.start;
                    for (const auto& slice : targetClip.slices) {
                        if (clickBased) {
                            for (const auto& click : slice.asset.clicks) {
                                if (click.time >= slice.in
                                    && click.time < slice.in + slice.length) {
                                    events.append(Trigger{{sliceStart + click.time - slice.in, click.point},
                                                          sliceStart, sliceStart + slice.length});
                                }
                            }
                        } else {
                            for (const auto& key : slice.asset.keys) {
                                if (key.time >= slice.in && key.time < slice.in + slice.length) {
                                    events.append(Trigger{{sliceStart + key.time - slice.in, {}},
                                                          sliceStart, sliceStart + slice.length});
                                }
                            }
                        }
                        sliceStart += slice.length;
                    }
                    std::stable_sort(events.begin(), events.end(),
                        [](const Trigger& a, const Trigger& b) { return a.click.time < b.click.time; });
                    foundZoomClicks = zoom && !events.isEmpty();
                    QVector<qint64> starts;
                    QVector<Trigger> triggers;
                    QVector<qint64> lastEvents;
                    for (const auto& event : events) {
                        if (zoom && event.end - event.begin < minimumZoom) {
                            continue;
                        }
                        const auto start = std::clamp(event.click.time - lead,
                            zoom ? event.begin : minStart, zoom ? event.end - 100 : maxStart);
                        if (!starts.isEmpty() && (!zoom || event.begin == triggers.last().begin)) {
                            const auto difference = event.click.point - triggers.last().click.point;
                            const bool close = zoom && event.click.time - lastEvents.last() <= automatic.mergeMs
                                && std::hypot(difference.x(), difference.y()) <= automatic.mergeRadius;
                            if (start - starts.last() < 100 || close) {
                                lastEvents.last() = event.click.time;
                                continue;
                            }
                        }
                        starts.append(start);
                        triggers.append(event);
                        lastEvents.append(event.click.time);
                    }
                    if (!starts.isEmpty()) {
                        QVector<Effect> candidates;
                        for (int i = 0; i < starts.size(); ++i) {
                            const auto cut = zoom ? triggers[i].end : targetClip.end();
                            qint64 end = std::min(cut, std::max(starts[i] + 100, lastEvents[i] + tail));
                            if (i + 1 < starts.size()) {
                                end = std::min(end, starts[i + 1]);
                            }
                            const auto length = end - starts[i];
                            if (length < 100) {
                                continue;
                            }
                            if (zoom && length < minimumZoom) {
                                const bool continues = automatic.connect && i + 1 < starts.size()
                                    && triggers[i].begin == triggers[i + 1].begin && end == starts[i + 1];
                                const bool connected = automatic.connect && !candidates.isEmpty()
                                    && candidates.back().autoScene == triggers[i].begin
                                    && candidates.back().start + candidates.back().length == starts[i];
                                if (!continues && !connected) {
                                    continue;
                                }
                            }
                            Effect candidate = makeEffect(effectKind, starts[i], length);
                            if (flows) {
                                candidate.autoTarget = triggers[i].click.point;
                                candidate.triggerOffset = std::min(triggers[i].click.time - starts[i], length - 1);
                            }
                            if (zoom) {
                                candidate.autoScene = triggers[i].begin;
                                candidate.zoom = automatic.zoom;
                                candidate.animation = automatic.leadMs;
                                candidate.cameraExitMs = automatic.returnMs;
                                candidate.connectAuto = automatic.connect;
                            } else if (keyBased) {
                                // Fast typing changes the cap immediately instead of repeatedly fading.
                                candidate.enterAnimation = candidates.isEmpty()
                                    || candidates.back().start + candidates.back().length != starts[i];
                                candidate.exitAnimation = i + 1 == starts.size() || end != starts[i + 1];
                            }
                            candidates.append(candidate);
                        }
                        const auto fitsTrack = [&](int track) {
                            for (const auto& candidate : candidates) {
                                for (const auto& other : project.effects) {
                                    if (other.track == track
                                        && candidate.start < other.start + other.length
                                        && other.start < candidate.start + candidate.length) {
                                        return false;
                                    }
                                }
                            }
                            return true;
                        };
                        int chosen = -1;
                        if (preferredTrack >= 0 && preferredTrack < project.tracks.size()
                            && fitsTrack(preferredTrack)) {
                            chosen = preferredTrack;
                        } else {
                            for (int t = 0; t < project.tracks.size(); ++t) {
                                if (fitsTrack(t)) {
                                    chosen = t;
                                    break;
                                }
                            }
                        }
                        if (chosen < 0) {
                            chosen = std::max(nextNewTrack, int(project.tracks.size()));
                            nextNewTrack = chosen + 1;
                        }
                        for (auto& candidate : candidates) {
                            candidate.track = chosen;
                            planned.append(candidate);
                        }
                    }
                }
                if (planned.isEmpty() && !foundZoomClicks) {
                    // 没有录制点击（或不是点击放大）：仍在指针处放一个效果。
                    const qint64 start = std::clamp(request.time, minStart, maxStart);
                    const int kindValue = kind;
                    if (kindValue != int(EffectKind::Key) && kindValue != int(EffectKind::Camera)) {
                        const auto hit = project.at(start);
                        qint64 distance = clickSnapDistance(pixelsPerSecond);
                        qint64 snapped = start;
                        for (const auto& click : hit.slice.asset.clicks) {
                            const qint64 clickTime = hit.timelineStart + click.time - hit.slice.in;
                            if (clickTime >= hit.timelineStart
                                && clickTime < hit.timelineStart + hit.slice.length
                                && std::abs(clickTime - start) < distance) {
                                distance = std::abs(clickTime - start);
                                snapped = clickTime;
                            }
                        }
                        place(std::clamp(snapped, minStart, maxStart));
                    } else {
                        place(start);
                    }
                }
            } else {
                qint64 start = std::clamp<qint64>(request.time, 0, duration - 100);
                if (kind != int(EffectKind::Key) && kind != int(EffectKind::Camera)) {
                    const auto hit = project.at(start);
                    qint64 distance = clickSnapDistance(pixelsPerSecond);
                    qint64 snapped = start;
                    for (const auto& click : hit.slice.asset.clicks) {
                        const qint64 clickTime = hit.timelineStart + click.time - hit.slice.in;
                        if (clickTime >= hit.timelineStart
                            && clickTime < hit.timelineStart + hit.slice.length
                            && std::abs(clickTime - start) < distance) {
                            distance = std::abs(clickTime - start);
                            snapped = clickTime;
                        }
                    }
                    start = std::clamp(snapped, qint64(0), duration - 100);
                }
                place(start);
            }
            if (planned.isEmpty()) {
                return next;
            }
            next.visible = true;
            next.effect = true;
            next.kind = kind;
            next.start = planned.front().start;
            next.length = planned.front().length;
            next.track = planned.front().track;
            next.title = planned.size() > 1
                ? tr("%1 × %2 · 放置预览").arg(effectName(static_cast<EffectKind>(kind)))
                      .arg(planned.size())
                : effectName(static_cast<EffectKind>(kind)) + QStringLiteral(" · 放置预览");
            next.effects = planned;
            return next;
        }
        const qint64 length = options.mediaLength < 0 ? request.mediaLength : options.mediaLength;
        const int row = preferredTrack;
        if (!isVideoRow(row) || length <= 0 || length > request.mediaLength) {
            return next;
        }
        // 第一个素材还没有任何项目时长可以限制，必须允许直接放到指针所在的时间位置。
        const qint64 latestStart = std::max<qint64>(0, qint64(24 * 3600000) - length);
        qint64 start = std::clamp<qint64>(request.time, 0, latestStart);
        // 素材的吸附同样按屏幕像素换算：离同轨片段边缘在 8px 内才吸过去；
        // 处在片段中间时不给预览，而不是不管缩放到哪都直接弹到片段末尾。
        const qint64 snap = clickSnapDistance(pixelsPerSecond);
        qint64 best = start;
        qint64 bestDistance = snap + 1;
        for (const auto& clip : project.clips) {
            if (clip.track != row) {
                continue;
            }
            const qint64 after = std::abs(start - clip.end());
            if (after <= snap && after < bestDistance) {
                best = clip.end();
                bestDistance = after;
            }
            const qint64 beforeStart = clip.start - length;
            if (beforeStart >= 0) {
                const qint64 before = std::abs(start - beforeStart);
                if (before <= snap && before < bestDistance) {
                    best = beforeStart;
                    bestDistance = before;
                }
            }
        }
        start = best;
        for (const auto& clip : project.clips) {
            if (clip.track == row && start < clip.end() && start + length > clip.start) {
                return next;
            }
        }
        next.visible = true;
        next.effect = false;
        next.path = request.path;
        next.start = start;
        next.length = length;
        next.track = row;
        next.title = QFileInfo(request.path).fileName() + QStringLiteral(" · 放置预览");
        return next;
    }

private:
    bool computeDropPreview(const QPointF& point)
    {
        const auto request = dropRequestAt(point);
        dropPreview = request ? planDrop(*request, {}) : DropPreview{};
        return dropPreview.visible;
    }
    bool updateDropPreview(const QPointF& point)
    {
        const bool wasVisible = dropPreview.visible;
        const qint64 oldEnd = previewEnd();
        const bool ok = computeDropPreview(point);
        const qint64 newEnd = previewEnd();
        if (wasVisible != dropPreview.visible || oldEnd != newEnd) {
            updateGeometryForDuration();
        }
        return ok;
    }

    void clearDropPreview()
    {
        const bool hadPreview = dropPreview.visible;
        dropPreview = DropPreview{};
        dragActive = false;
        dragEffect = false;
        dragConfigure = false;
        dragKind = -1;
        dragPath.clear();
        dragLength = 0;
        if (edgeTimer) {
            edgeTimer->stop();
        }
        if (hadPreview) {
            updateGeometryForDuration();
        } else {
            update();
        }
    }
};



} // namespace hydrocap::gui::editor
