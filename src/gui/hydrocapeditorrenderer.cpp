#include "gui/hydrocapeditorrenderer.h"

#include <QFont>
#include <QFontMetrics>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QRadialGradient>
#include <QTransform>

#include <algorithm>
#include <cmath>
#include <limits>

namespace hydrocap::gui::editor {

const Effect* connectedEffect(const Project& project, const Effect& effect, bool previous)
{
    if (effect.autoRun == 0) {
        return nullptr;
    }
    for (const auto& other : project.effects) {
        if (previous ? autoConnects(other, effect) : autoConnects(effect, other)) {
            return &other;
        }
    }
    return nullptr;
}

double effectMix(const Effect& effect, qint64 time, const Effect* previous, const Effect* next)
{
    if (effect.animation <= 0) {
        return 1.0;
    }
    const qint64 elapsed = time - effect.start;
    const bool enter = effect.enterAnimation && !previous;
    const bool exit = effect.exitAnimation && !next;
    const qint64 duration = std::min<qint64>(effect.animation,
        std::max<qint64>(1, enter && exit ? effect.length / 2 : effect.length));
    double mix = std::clamp(std::min(enter ? elapsed : duration,
        exit ? effect.length - elapsed : duration) / double(duration), 0.0, 1.0);
    if (effect.curve == 1) {
        mix = smoothStep(mix);
    } else if (effect.curve == 2) {
        mix = 1 - std::pow(1 - mix, 3);
    }
    return std::clamp(mix, 0.0, 1.0);
}

QPointF clickedPoint(const Project& project, const Effect& effect, qint64 time,
                     EffectClick& result)
{
    auto hit = project.at(time);
    if (hit.slice.length <= 0) {
        hit = project.at(effect.start);
    }
    QPointF point(.5, .5);
    result = {};
    const qint64 focusTime = effect.follow ? time : effect.start;
    if (hit.slice.length > 0) {
        const auto& clicks = hit.slice.asset.clicks;
        result.hasEvents = !clicks.isEmpty();
        qint64 bestTime = -1;
        qint64 nearDistance = std::numeric_limits<qint64>::max();
        QPointF bestPoint(.5, .5);
        QPointF nearPoint(.5, .5);
        for (const auto& click : clicks) {
            if (click.time < hit.slice.in || click.time >= hit.slice.in + hit.slice.length) {
                continue;
            }
            const qint64 eventTime = hit.timelineStart + click.time - hit.slice.in;
            if (eventTime <= focusTime && eventTime >= effect.start - 50 && eventTime > bestTime) {
                bestTime = eventTime;
                bestPoint = click.point;
            }
            const qint64 distance = std::llabs(eventTime - effect.start);
            if (distance < nearDistance) {
                nearDistance = distance;
                nearPoint = click.point;
            }
        }
        if (bestTime >= 0) {
            point = bestPoint;
            result.age = time - bestTime;
        } else if (nearDistance <= 500) {
            point = nearPoint;
        }
    }
    point += effect.offset;
    result.point = QPointF(std::clamp(point.x(), 0.0, 1.0),
                           std::clamp(point.y(), 0.0, 1.0));
    return result.point;
}

QPointF rawCursorPoint(const Project& project, const Effect& effect, qint64 sampleTime)
{
    auto hit = project.at(sampleTime);
    if (hit.slice.length <= 0) {
        hit = project.at(effect.start);
    }
    if (hit.slice.length > 0) {
        const auto& pointer = hit.slice.asset.pointer;
        const qint64 sliceBegin = hit.slice.in;
        const qint64 sliceEnd = hit.slice.in + hit.slice.length;
        const auto compare = [](const Click& sample, qint64 value) { return sample.time < value; };
        const auto begin = std::lower_bound(pointer.cbegin(), pointer.cend(), sliceBegin, compare);
        const auto end = std::lower_bound(begin, pointer.cend(), sliceEnd, compare);
        if (begin != end) {
            const qint64 local = std::clamp(hit.slice.in + sampleTime - hit.timelineStart,
                                            sliceBegin, sliceEnd - 1);
            const auto next = std::upper_bound(begin, end, local,
                [](qint64 value, const Click& move) { return value < move.time; });
            QPointF point = begin->point;
            if (next != begin) {
                const auto& previous = *std::prev(next);
                point = previous.point;
                if (next != end) {
                    const auto span = next->time - previous.time;
                    // Hold steady across long gaps; interpolate normally for dense pointer samples.
                    const double mix = span <= 450 ? (local - previous.time) / double(span)
                                                 : smoothStep(1.0 - (next->time - local) / 220.0);
                    point = previous.point + (next->point - previous.point) * mix;
                }
            }
            point += effect.offset;
            return QPointF(std::clamp(point.x(), 0.0, 1.0),
                           std::clamp(point.y(), 0.0, 1.0));
        }
    }
    EffectClick click;
    return clickedPoint(project, effect, sampleTime, click);
}

QPointF cursorPoint(const Project& project, const Effect& effect, qint64 time)
{
    const auto target = [&]() {
        const auto point = *effect.autoTarget + effect.offset;
        return QPointF(std::clamp(point.x(), 0.0, 1.0), std::clamp(point.y(), 0.0, 1.0));
    };
    if (effect.autoTarget && (!effect.follow || time <= effect.start + effect.triggerOffset)) {
        return target();
    }
    if (!effect.follow || effect.kind == EffectKind::Mosaic || effect.kind == EffectKind::Flash) {
        return rawCursorPoint(project, effect, effect.follow ? time : effect.start);
    }
    // Time-domain filter: the result does not depend on playback or seek order.
    const auto hit = project.at(time);
    const qint64 begin = std::max(effect.start, hit.timelineStart);
    const qint64 end = std::min(effect.start + effect.length - 1,
                                hit.timelineStart + hit.slice.length - 1);
    if (begin > end) {
        return rawCursorPoint(project, effect, time);
    }
    const qint64 signalStart = effect.autoTarget ? std::max(begin, effect.start + effect.triggerOffset)
                                                : begin;
    if (signalStart > end) {
        return rawCursorPoint(project, effect, time);
    }
    const auto sample = [&](qint64 delta) {
        return rawCursorPoint(project, effect, std::clamp(time + delta, signalStart, end));
    };
    const auto smoothed = (sample(-90) + sample(-45) * 2 + sample(0) * 3
                         + sample(45) * 2 + sample(90)) / 9;
    if (effect.autoTarget) {
        const auto origin = target();
        return origin + (smoothed - origin) * smoothStep((time - signalStart) / 110.0);
    }
    return smoothed;
}

bool keyEventAge(const Project& project, const Effect& effect, qint64 time,
                 qint64& age, qint64& visibleMs, QString& label)
{
    const auto hit = project.at(time);
    if (hit.slice.length <= 0) {
        return false;
    }
    visibleMs = std::max<qint64>(300, effect.length);
    label.clear();
    const auto& keys = hit.slice.asset.keys;
    if (keys.isEmpty()) {
        age = -1;
        return true;
    }
    const qint64 local = hit.slice.in + time - hit.timelineStart;
    const auto event = std::upper_bound(keys.begin(), keys.end(), local,
                                        [](qint64 value, const KeyEvent& key) {
                                            return value < key.time;
                                        });
    if (event == keys.begin()) {
        return false;
    }
    const auto& key = *std::prev(event);
    if (key.time < hit.slice.in) {
        return false;
    }
    const qint64 eventTime = hit.timelineStart + key.time - hit.slice.in;
    if (eventTime < effect.start - 50 || eventTime >= effect.start + effect.length) {
        return false;
    }
    age = time - eventTime;
    if (age < 0 || age >= visibleMs) {
        return false;
    }
    label = key.label;
    return true;
}

QPointF effectAnchor(const Project& project, const Effect& original, qint64 time)
{
    Effect effect = original;
    effect.offset = {propertyAt(original, Property::X, time), propertyAt(original, Property::Y, time)};
    if (effect.kind == EffectKind::Key) {
        return QPointF(std::clamp(0.5 + effect.offset.x(), 0.0, 1.0),
                       std::clamp(0.86 + effect.offset.y(), 0.0, 1.0));
    }
    if (effect.kind == EffectKind::Label) {
        return QPointF(std::clamp(0.5 + effect.offset.x(), 0.0, 1.0),
                       std::clamp(0.5 + effect.offset.y(), 0.0, 1.0));
    }
    if (followsMouse(effect.kind)) {
        return cursorPoint(project, effect, time);
    }
    EffectClick click;
    return clickedPoint(project, effect, time, click);
}

EffectPose effectPose(const Project& project, const Effect& effect, qint64 time)
{
    const auto* previous = connectedEffect(project, effect, true);
    const auto* next = connectedEffect(project, effect, false);
    const double mix = effectMix(effect, time, previous, next);
    auto center = effectAnchor(project, effect, time);
    double zoom = propertyAt(effect, Property::Scale, time);
    double radius = propertyAt(effect, Property::Radius, time);
    double opacity = propertyAt(effect, Property::Opacity, time);
    double weight = 1;
    if (previous) {
        const auto transition = std::clamp<qint64>(effect.animation, 1, effect.length);
        weight = smoothStep((time - effect.start) / double(transition));
        if (weight < 1) {
            const auto last = effect.start - 1;
            const auto from = effectAnchor(project, *previous, last);
            const auto blend = [weight](double before, double now) {
                return before + (now - before) * weight;
            };
            center = from + (center - from) * weight;
            zoom = blend(propertyAt(*previous, Property::Scale, last), zoom);
            radius = blend(propertyAt(*previous, Property::Radius, last), radius);
            opacity = blend(propertyAt(*previous, Property::Opacity, last), opacity);
        }
    }
    return {center, zoom, radius, mix, opacity, weight};
}

std::shared_ptr<const editor::CameraPath> cameraPath(const Project& project, const Effect& effect)
{
    // Retain the shared Qt list storage as the cache version. An edit detaches it;
    // seeks and playback don't. Each export snapshot owns a separate cache instance.
    auto& cache = project.cameraCache;
    if (cache.clips.constData() != project.clips.constData()
        || cache.effects.constData() != project.effects.constData()) {
        cache.clips = project.clips;
        cache.effects = project.effects;
        cache.paths.clear();
    }
    const auto indexOf = [&](const Effect& shot) { return &shot - project.effects.constData(); };
    const auto index = indexOf(effect);
    if (const auto existing = cache.paths.constFind(index); existing != cache.paths.cend()) {
        return *existing;
    }

    QVector<const Effect*> group{&effect};
    if (effect.autoRun != 0 && effect.connectAuto) {
        QVector<const Effect*> ordered;
        for (const auto& shot : project.effects) {
            if (shot.autoRun == effect.autoRun && shot.track == effect.track && shot.kind == effect.kind) {
                ordered.append(&shot);
            }
        }
        std::sort(ordered.begin(), ordered.end(), [](const Effect* a, const Effect* b) { return a->start < b->start; });
        const auto joins = [](const Effect* a, const Effect* b) {
            return autoConnects(*a, *b) && trackingEnabled(*a) && trackingEnabled(*b);
        };
        auto first = std::find(ordered.cbegin(), ordered.cend(), &effect);
        auto past = first + 1;
        while (first != ordered.cbegin() && joins(*(first - 1), *first)) {
            --first;
        }
        while (past != ordered.cend() && joins(*(past - 1), *past)) {
            ++past;
        }
        group = QVector<const Effect*>(first, past);
    }

    editor::CameraPath input;
    QVector<editor::CameraSettingsSpan> settings;
    const auto groupEnd = group.back()->start + group.back()->length;
    const auto step = std::max<qint64>(12, (groupEnd - group.front()->start) / 180000);
    QPointF last(.5, .5);
    for (const auto* shot : group) {
        settings.append(editor::CameraSettingsSpan{shot->start, shot->camera});
        const auto end = shot->start + shot->length;
        const auto trigger = std::clamp(shot->start + shot->triggerOffset, shot->start, end - 1);
        auto raw = *shot;
        raw.offset = {};
        raw.follow = true;
        const auto sample = [&](qint64 time, bool plannedFocus) {
            if (shot->autoTarget && time <= trigger) {
                last = *shot->autoTarget;
            } else {
                const auto hit = project.at(time);
                if (hit.slice.length > 0 && !hit.slice.asset.pointer.isEmpty()) {
                    last = rawCursorPoint(project, raw, time);
                }
            }
            input.append(editor::CameraSample{time, last, propertyAt(*shot, Property::Scale, time),
                plannedFocus, plannedFocus});
        };
        for (auto time = shot->start; time < end; time += step) {
            sample(time, time == shot->start && shot->autoTarget.has_value());
        }
        if (input.back().time != end - 1) {
            sample(end - 1, false);
        }
        // Preserve actual clicks even when they fall between timer samples; only the
        // visible slice supplies input. This also retains events in merged click clusters.
        for (const auto& clip : project.clips) {
            if (clip.start >= end || clip.end() <= shot->start) {
                continue;
            }
            auto start = clip.start;
            for (const auto& slice : clip.slices) {
                const auto lower = slice.in + std::max<qint64>(0, (shot->autoTarget ? trigger : shot->start) - start);
                const auto upper = slice.in + std::min(slice.length, end - start);
                if (lower < upper) {
                    const auto& clicks = slice.asset.clicks;
                    const auto first = std::lower_bound(clicks.cbegin(), clicks.cend(), lower,
                        [](const Click& click, qint64 t) { return click.time < t; });
                    for (auto click = first; click != clicks.cend() && click->time < upper; ++click) {
                        const auto t = start + click->time - slice.in;
                        const auto visible = project.at(t);
                        if (visible.timelineStart == start && visible.slice.asset.path == slice.asset.path
                            && visible.slice.in == slice.in) {
                            input.append(editor::CameraSample{t, click->point,
                                         propertyAt(*shot, Property::Scale, t), true});
                        }
                    }
                }
                start += slice.length;
            }
        }
    }
    const auto path = std::make_shared<const editor::CameraPath>(
        editor::buildCameraPath(input, group.front()->camera, settings));
    for (const auto* shot : group) {
        cache.paths.insert(indexOf(*shot), path);
    }
    return path;
}

QPointF cameraFocus(const Project& project, const Effect& effect, qint64 time)
{
    const auto fallback = effect.autoTarget.value_or(QPointF(.5, .5));
    if (trackingEnabled(effect)) {
        return editor::cameraSubjectAt(*cameraPath(project, effect), time, fallback);
    }
    return effect.manualFocus.value_or(fallback);
}

QPointF cameraSubject(const Project& project, const Effect& effect, qint64 time)
{
    const QPointF offset(propertyAt(effect, Property::X, time), propertyAt(effect, Property::Y, time));
    return cameraFocus(project, effect, time) + offset;
}

CameraPose blendCamera(CameraPose from, const CameraPose& to, double weight)
{
    from.center += (to.center - from.center) * weight;
    from.zoom += (to.zoom - from.zoom) * weight;
    return from;
}

double cameraEnvelope(const Effect& effect, qint64 time, bool previous, bool next)
{
    auto in = effect.enterAnimation && !previous ? effect.animation : 0;
    auto out = effect.exitAnimation && !next ? effect.cameraExitMs : 0;
    const auto interpolation = effect.curve == 0 ? Curve::Linear
        : effect.curve == 2 ? Curve::EaseOut : effect.curve == 3 ? Curve::EaseIn : Curve::Smooth;
    if (effect.kind == EffectKind::Zoom) {
        return editor::zoomEnvelope(time - effect.start, effect.length, in, out, interpolation,
            !previous && !next);
    }
    if (in + out > effect.length) {
        const auto total = in + out;
        in = int(qRound64(effect.length * in / double(total)));
        out = int(effect.length) - in;
    }
    const auto elapsed = time - effect.start;
    double t = 1;
    if (in > 0) {
        t = std::min(t, elapsed / double(in));
    }
    if (out > 0) {
        t = std::min(t, (effect.length - elapsed) / double(out));
    }
    return editor::progress(Keyframe{0, 0, interpolation}, t);
}

CameraPose cameraView(const Project& project, qint64 time)
{
    QList<const Effect*> shots;
    for (int index = 0; index < project.effects.size(); ++index) {
        const auto& effect = project.effects[index];
        if (isCameraEffect(effect.kind)
            && time >= effect.start && time < effect.start + effect.length) {
            shots.append(&effect);
        }
    }
    std::stable_sort(shots.begin(), shots.end(), [](const Effect* a, const Effect* b) {
        return a->track > b->track;
    });
    CameraPose result;
    for (const auto* effect : shots) {
        const auto* previous = connectedEffect(project, *effect, true);
        const auto* next = connectedEffect(project, *effect, false);
        auto goal = editor::cameraAt(cameraSubject(project, *effect, time),
                                     propertyAt(*effect, Property::Scale, time), effect->camera);
        if (previous) {
            const auto end = effect->start - 1;
            const auto transition = std::clamp<qint64>(effect->camera.settleMs, 1, effect->length);
            const auto t = editor::progress(Keyframe{0, 0, effect->camera.motionCurve},
                                             (time - effect->start) / double(transition));
            if (t < 1) {
                const auto source = trackingEnabled(*effect) && trackingEnabled(*previous)
                    ? cameraFocus(project, *effect, time) + QPointF(propertyAt(*previous, Property::X, end),
                                                                   propertyAt(*previous, Property::Y, end))
                    : cameraSubject(project, *previous, end);
                const auto from = editor::cameraAt(source,
                    propertyAt(*previous, Property::Scale, end), previous->camera);
                goal = blendCamera(from, goal, t);
            }
        }
        // Overlaps blend between views, never multiply independent zoom factors.
        const auto strength = cameraEnvelope(*effect, time, previous, next);
        if (strength > 0) {
            result = editor::clampCameraPose(blendCamera(result, goal, strength), effect->camera.limitToSource);
        }
    }
    return result;
}

QImage renderFrame(const QImage& source, const Project& project, qint64 time,
                   const QSize& size)
{
    QImage result(size, QImage::Format_RGB32);
    result.fill(Qt::black);
    QPainter painter(&result);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    const QSize scaled = source.size().scaled(size, Qt::KeepAspectRatio);
    const QRectF frame(QPointF((size.width() - scaled.width()) / 2.0,
                               (size.height() - scaled.height()) / 2.0), scaled);
    const auto framePoint = [&](const QPointF& point) {
        return frame.topLeft() + QPointF(point.x() * frame.width(), point.y() * frame.height());
    };
    QList<const Effect*> enabled;
    for (const auto& effect : project.effects) {
        if (time >= effect.start && time < effect.start + effect.length) {
            enabled.append(&effect);
        }
    }
    std::stable_sort(enabled.begin(), enabled.end(), [](const Effect* a, const Effect* b) {
        return a->track > b->track;
    });

    painter.save();
    const auto view = cameraView(project, time);
    painter.setClipRect(frame);
    painter.translate(frame.center());
    painter.scale(view.zoom, view.zoom);
    painter.translate(-framePoint(view.center));
    painter.drawImage(frame, source);
    const QTransform zoomTransform = painter.transform();
    painter.restore();

    for (const auto* item : enabled) {
        const auto& effect = *item;
        if (isCameraEffect(effect.kind)) {
            continue;
        }
        const auto pose = effectPose(project, effect, time);
        const double presence = effect.kind == EffectKind::Mosaic ? 1.0 : pose.mix * pose.opacity;
        switch (effect.kind) {
        case EffectKind::Zoom:
        case EffectKind::Camera:
            break;
        case EffectKind::Circle: {
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            const double radius = std::max(8.0, size.height() * pose.radius);
            QRadialGradient shade(center, radius * 1.22);
            shade.setColorAt(0.78, Qt::transparent);
            shade.setColorAt(1.0, QColor(0, 0, 0, qRound(150 * presence)));
            painter.fillRect(result.rect(), shade);
            painter.setPen(QPen(QColor(255, 255, 255, qRound(235 * presence)),
                                std::max(2.0, radius / 16)));
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(center, radius, radius);
            painter.setPen(QPen(QColor(255, 214, 120, qRound(200 * presence)), 2));
            painter.drawEllipse(center, radius * 0.72, radius * 0.72);
            break;
        }
        case EffectKind::Key: {
            qint64 age = -1;
            qint64 visibleMs = 0;
            QString keyLabel;
            if (!keyEventAge(project, effect, time, age, visibleMs, keyLabel)) {
                break;
            }
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            double pop = 1.0;
            double alpha = presence;
            if (age >= 0) {
                pop = 0.86 + 0.14 * (1 - std::pow(1 - std::clamp(age / 115.0, 0.0, 1.0), 3));
            }
            QFont font;
            font.setPixelSize(std::max(20, int(size.height() * 0.065)));
            font.setBold(true);
            painter.setFont(font);
            const double pad = std::max(18, int(size.height() * 0.035));
            const double keyHeight = std::max(64.0, double(size.height()) * 0.14);
            const double keyWidth = keyLabel.isEmpty()
                ? keyHeight
                : std::max(64.0, painter.fontMetrics().horizontalAdvance(keyLabel) + pad * 2);
            painter.save();
            painter.translate(center);
            painter.scale(pop, pop);
            painter.setOpacity(alpha);
            const QRectF cap(-keyWidth / 2.0, -keyHeight / 2.0, keyWidth, keyHeight);
            QPainterPath shadow;
            shadow.addRoundedRect(cap.translated(0, 8), 12, 12);
            painter.fillPath(shadow, QColor(0, 0, 0, 120));
            QLinearGradient side(0, cap.top(), 0, cap.bottom() + 8);
            side.setColorAt(0, QColor("#c8d2e2"));
            side.setColorAt(1, QColor("#8f9db3"));
            painter.setPen(Qt::NoPen);
            painter.setBrush(side);
            painter.drawRoundedRect(cap.translated(0, 5), 12, 12);
            QLinearGradient face(0, cap.top(), 0, cap.bottom());
            face.setColorAt(0, QColor("#ffffff"));
            face.setColorAt(0.55, QColor("#eef3fb"));
            face.setColorAt(1, QColor("#d7e0ed"));
            painter.setPen(QPen(QColor(255, 255, 255, 210), 1.5));
            painter.setBrush(face);
            painter.drawRoundedRect(cap, 12, 12);
            painter.setPen(QPen(QColor(255, 255, 255, 150), 1));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(cap.adjusted(4, 4, -4, -4), 9, 9);
            if (!keyLabel.isEmpty()) {
                painter.setPen(QColor("#1d2533"));
                painter.drawText(cap, Qt::AlignCenter, keyLabel);
            } else {
                // 没有记录具体按键名时画一个按键帽图标，而不是文字提示。
                const double cellW = std::max(7.0, keyWidth * 0.12);
                const double cellH = std::max(5.0, keyHeight * 0.10);
                const double gap = cellW * 0.35;
                const double totalW = 3 * cellW + 2 * gap;
                const double totalH = 2 * cellH + gap;
                const QPointF origin(-totalW / 2.0, -totalH / 2.0);
                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor("#334155"));
                for (int row = 0; row < 2; ++row) {
                    for (int col = 0; col < 3; ++col) {
                        painter.drawRoundedRect(
                            QRectF(origin.x() + col * (cellW + gap), origin.y() + row * (cellH + gap),
                                   cellW, cellH), 2, 2);
                    }
                }
            }
            painter.restore();
            break;
        }
        case EffectKind::Mosaic: {
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            const double radius = std::max(8.0, size.height() * pose.radius);
            const QRect region = QRectF(center.x() - radius, center.y() - radius,
                                        radius * 2, radius * 2)
                                     .toAlignedRect().intersected(result.rect());
            if (region.isEmpty()) {
                break;
            }
            const int block = std::max(3, int(size.height() * effect.blockSize));
            const int smallWidth = std::max(1, region.width() / block);
            const int smallHeight = std::max(1, region.height() / block);
            const QImage patch = result.copy(region);
            const QImage pixel = patch.scaled(smallWidth, smallHeight, Qt::IgnoreAspectRatio,
                                              Qt::FastTransformation)
                                     .scaled(region.size(), Qt::IgnoreAspectRatio,
                                             Qt::FastTransformation);
            painter.save();
            painter.setOpacity(presence);
            QPainterPath clip;
            clip.addEllipse(center, radius, radius);
            painter.setClipPath(clip);
            painter.drawImage(region.topLeft(), pixel);
            painter.restore();
            painter.setPen(QPen(QColor(255, 255, 255, qRound(180 * presence)), 2));
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(center, radius, radius);
            break;
        }
        case EffectKind::Flash: {
            EffectClick click;
            clickedPoint(project, effect, time, click);
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            const qint64 elapsed = time - effect.start;
            double progress = 0.0;
            bool active = true;
            if (click.hasEvents) {
                if (click.age < 0 || click.age > effect.animation) {
                    active = false;
                } else {
                    progress = std::clamp(click.age / double(std::max<qint64>(1, effect.animation)),
                                          0.0, 1.0);
                }
            } else {
                const qint64 period = std::max<qint64>(350, effect.animation);
                progress = (elapsed % period) / double(period);
            }
            if (!active) {
                break;
            }
            const double baseRadius = std::max(24.0, size.height() * effect.radius);
            const double radius = baseRadius * (0.55 + progress * 1.15);
            const double attack = effect.enterAnimation ? smoothStep(progress / 0.12) : 1.0;
            const double release = effect.exitAnimation ? std::pow(1.0 - progress, 1.7) : 1.0;
            const double alpha = attack * release * pose.opacity;
            QRadialGradient glow(center, radius * 1.6);
            glow.setColorAt(0, QColor(255, 255, 240, qRound(230 * alpha)));
            glow.setColorAt(0.35, QColor(255, 220, 120, qRound(170 * alpha)));
            glow.setColorAt(1, QColor(255, 170, 60, 0));
            painter.setPen(Qt::NoPen);
            painter.setBrush(glow);
            painter.drawEllipse(center, radius * 1.6, radius * 1.6);
            const double core = baseRadius * (0.32 + 0.18 * progress);
            painter.setBrush(QColor(255, 252, 235, qRound(210 * alpha * (1.0 - progress * 0.7))));
            painter.drawEllipse(center, core, core);
            painter.setBrush(Qt::NoBrush);
            for (int ring = 0; ring < 3; ++ring) {
                const double r = radius * (0.55 + ring * 0.32);
                const double ringAlpha = alpha * (1.0 - ring * 0.22);
                painter.setPen(QPen(QColor(255, 232, 155, qRound(240 * ringAlpha)),
                                    std::max(2.5, baseRadius * 0.075 - ring * 1.2)));
                painter.drawEllipse(center, r, r);
            }
            painter.setPen(QPen(QColor(255, 245, 200, qRound(210 * alpha)),
                                std::max(2.0, baseRadius * 0.045)));
            const double arm = radius * 1.15;
            painter.drawLine(QPointF(center.x() - arm, center.y()),
                             QPointF(center.x() + arm, center.y()));
            painter.drawLine(QPointF(center.x(), center.y() - arm),
                             QPointF(center.x(), center.y() + arm));
            break;
        }
        case EffectKind::Label: {
            const QPointF center = zoomTransform.map(framePoint(pose.center));
            QFont font;
            font.setPixelSize(std::max(16, int(size.height() * 0.055
                                                * std::max(0.3, pose.zoom))));
            font.setBold(true);
            painter.setFont(font);
            auto text = effect.text.isEmpty() ? QObject::tr("文字标注") : effect.text;
            text = painter.fontMetrics().elidedText(text, Qt::ElideRight,
                                                    int(size.width() * 0.78));
            const int padX = std::max(14, int(size.height() * 0.035));
            const double w = painter.fontMetrics().horizontalAdvance(text) + padX * 2;
            const double h = painter.fontMetrics().height() + 20;
            const QRectF box(center.x() - w / 2.0, center.y() - h / 2.0, w, h);
            painter.save();
            painter.setOpacity(presence);
            QPainterPath shadow;
            shadow.addRoundedRect(box.translated(0, 4), 10, 10);
            painter.fillPath(shadow, QColor(0, 0, 0, 95));
            painter.setPen(QPen(QColor(255, 255, 255, 90), 1));
            painter.setBrush(QColor(15, 21, 31, 200));
            painter.drawRoundedRect(box, 10, 10);
            painter.setPen(QColor("#f7fbff"));
            painter.drawText(box, Qt::AlignCenter, text);
            painter.restore();
            break;
        }
        }
    }
    painter.end();
    return result;
}


} // namespace hydrocap::gui::editor
