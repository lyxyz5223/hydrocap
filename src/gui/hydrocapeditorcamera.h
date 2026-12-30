#pragma once

#include "gui/hydrocapeditoranimation.h"

#include <algorithm>
#include <cmath>

namespace hydrocap::gui::editor {

enum class CameraMode { Manual, Follow };

struct CameraSettings {
    CameraMode mode{CameraMode::Manual};
    double sensitivity{0.12}; // Output-space displacement threshold or half-width of the zoom safe area.
    double edgeMargin{0.13};
    int settleMs{360};
    int confirmMs{95};
    Curve motionCurve{Curve::Smooth};
    QPointF framing{.5, .5};
    bool limitToSource{true};
    double edgeResponse{1.0};
    bool holdSafeArea{false};
};

inline CameraSettings zoomFollowDefaults()
{
    CameraSettings settings;
    settings.mode = CameraMode::Follow;
    settings.sensitivity = .35;
    settings.settleMs = 1000;
    settings.confirmMs = 300;
    settings.edgeResponse = .40;
    settings.holdSafeArea = true;
    return settings;
}

struct CameraSettingsSpan {
    qint64 start; // Inclusive, in the same time coordinates as CameraSample::time.
    CameraSettings settings;
};

struct CameraPose {
    QPointF center{.5, .5};
    double zoom{1};

    QPointF map(QPointF source) const { return QPointF(.5, .5) + (source - center) * zoom; }
    QPointF unmap(QPointF output) const { return center + (output - QPointF(.5, .5)) / zoom; }
};

namespace camera_detail {

inline double finiteOr(double value, double fallback)
{
    return std::isfinite(value) ? value : fallback;
}

inline QPointF unitPoint(QPointF point, QPointF fallback = QPointF(.5, .5))
{
    return {std::clamp(finiteOr(point.x(), fallback.x()), 0.0, 1.0),
        std::clamp(finiteOr(point.y(), fallback.y()), 0.0, 1.0)};
}

inline double validZoom(double zoom)
{
    return std::isfinite(zoom) && zoom > 0 ? zoom : 1.0;
}

} // namespace camera_detail

inline CameraPose clampCameraPose(CameraPose pose, bool limitToSource)
{
    pose.zoom = camera_detail::validZoom(pose.zoom);
    pose.center = {camera_detail::finiteOr(pose.center.x(), .5),
        camera_detail::finiteOr(pose.center.y(), .5)};
    if (limitToSource) {
        // A zoom below one fits with borders; center it instead of adding asymmetric borders.
        const double half = .5 / std::max(1.0, pose.zoom);
        pose.center = {std::clamp(pose.center.x(), half, 1 - half),
            std::clamp(pose.center.y(), half, 1 - half)};
    }
    return pose;
}

inline CameraPose cameraAt(QPointF subject, double zoom, const CameraSettings& settings)
{
    zoom = camera_detail::validZoom(zoom);
    const QPointF offset = camera_detail::unitPoint(settings.framing) - QPointF(.5, .5);
    return clampCameraPose({camera_detail::unitPoint(subject) - offset / zoom, zoom},
        settings.limitToSource);
}

inline double zoomEnvelope(double elapsed, double length, double enter, double exit,
    Curve curve, bool isolated)
{
    const double requested = enter + exit;
    const double fit = requested > length ? length / requested : 1.0;
    const double peak = isolated ? fit : 1.0;
    enter *= fit;
    exit *= fit;
    const double t = std::clamp(std::min(enter > 0 ? elapsed / enter : 1.0,
        exit > 0 ? (length - elapsed) / exit : 1.0), 0.0, 1.0);
    // Zero velocity and acceleration at both ends of the default zoom ramp.
    const double weight = curve == Curve::Smooth ? t * t * t * (10 + t * (6 * t - 15))
        : progress(Keyframe{0, 0, curve}, t);
    return peak * weight;
}

struct CameraSample {
    qint64 time;
    QPointF subject;
    double zoom;
    bool priority{false};
    bool plannedFocus{false};
};

using CameraPath = QVector<CameraSample>;

namespace camera_detail {

inline double length(QPointF v) { return std::hypot(v.x(), v.y()); }

// The caller supplies ordered endpoints. Unsigned subtraction also handles the
// full qint64 range without overflow or the precision loss of two double casts.
inline double elapsed(qint64 start, qint64 end)
{
    return static_cast<double>(static_cast<quint64>(end) - static_cast<quint64>(start));
}

inline double edgeUrgency(QPointF cursor, QPointF focus, double zoom, double margin,
    const CameraSettings& settings)
{
    if (margin == 0) {
        return 0;
    }
    const CameraPose pose = cameraAt(focus, zoom, settings);
    const QPointF shift = cameraAt(cursor, zoom, settings).center - pose.center;
    const QPointF projected = pose.map(cursor);
    const auto urgency = [margin](double component, double correction) {
        // Don't accelerate a pan that can't help the edge (e.g. already clamped there).
        if (std::abs(correction) < 1e-9) {
            return 0.0;
        }
        const double clearance = correction > 0 ? 1 - component : component;
        return std::clamp((margin - clearance) / margin, 0.0, 1.0);
    };
    return std::max(urgency(projected.x(), shift.x()), urgency(projected.y(), shift.y()));
}

inline QPointF safeAreaCorrection(QPointF offset, double radius)
{
    // Move the breached axes just inside the safe area so jitter at its boundary won't retrigger.
    const double inset = radius * .77;
    const auto correction = [radius, inset](double value) {
        return std::abs(value) <= radius ? 0.0 : value - std::copysign(inset, value);
    };
    return {correction(offset.x()), correction(offset.y())};
}

// Exact step of a non-oscillatory two-pole tracker. Retargeting keeps the
// position and velocity; only the reference and acceleration change. A faster
// pole brakes an inherited velocity that would otherwise cross a nearby goal.
inline void advanceAxis(double& position, double& velocity, double goal,
    double slow, double fast, double dt)
{
    const double error = position - goal;
    if (std::abs(error) > 1e-12) {
        fast = std::max(fast, -velocity / error);
    }
    const double slowDecay = std::exp(-slow * dt);
    if (fast - slow < 1e-6 * slow) {
        const double slope = velocity + slow * error;
        position = goal + (error + slope * dt) * slowDecay;
        velocity = (velocity - slow * slope * dt) * slowDecay;
    } else {
        const double fastDecay = std::exp(-fast * dt);
        const double slowTerm = ((velocity + fast * error) / (fast - slow)) * slowDecay;
        const double fastTerm = ((-velocity - slow * error) / (fast - slow)) * fastDecay;
        position = goal + slowTerm + fastTerm;
        velocity = -slow * slowTerm - fast * fastTerm;
    }
    if (position < 0 || position > 1) {
        position = std::clamp(position, 0.0, 1.0);
        velocity = 0;
    }
}

struct Tracker {
    QPointF position;
    QPointF target;
    QPointF velocity; // Normalized source coordinates per millisecond.
    double span{0};

    void retarget(QPointF next)
    {
        target = next;
        span = length(target - position);
    }

    void step(double dt, double settle, Curve curve)
    {
        // Smooth reaches ~98% of a clean step at settleMs. The other curves
        // shape acceleration or plateau speed without restarting on retarget.
        QPointF drive = target;
        double slow = 5.83 / settle;
        double fast = slow;
        const QPointF error = target - position;
        const double distance = length(error);
        if (curve == Curve::Linear) {
            slow = fast = 9.0 / settle;
            const double cap = .4 * span;
            if (distance > cap && cap > 0) {
                drive = position + error * (cap / distance);
            }
        } else if (curve == Curve::EaseIn) {
            const double progress = span > 0 ? std::clamp(1 - distance / span, 0.0, 1.0) : 1;
            slow = fast = (3.4 + 6.0 * progress) / settle;
        } else if (curve == Curve::EaseOut) {
            slow = 4.3 / settle;
            fast = 16.0 / settle;
        }
        // Hold and Bezier have no physical tracking semantics; use Smooth.
        advanceAxis(position.rx(), velocity.rx(), drive.x(), slow, fast, dt);
        advanceAxis(position.ry(), velocity.ry(), drive.y(), slow, fast, dt);
    }

    void advance(double dt, double settle, Curve curve)
    {
        if (dt > 8 * settle) {
            // A discontinuity in sampling is not a discontinuity in target time.
            position = target;
            velocity = {};
            return;
        }
        if (curve == Curve::Linear || curve == Curve::EaseIn) {
            // These profiles adapt to remaining distance; integrate large gaps
            // in smaller steps so the last computed drive isn't held too long.
            const int steps = std::max(1, static_cast<int>(std::ceil(dt / (.05 * settle))));
            for (int i = 0; i < steps; ++i) {
                step(dt / steps, settle, curve);
            }
        } else {
            step(dt, settle, curve);
        }
    }
};

} // namespace camera_detail

// Build a follow focus path. Manual/follow selection is made by the caller;
// this builder always stabilizes. Samples retain their time and zoom so focus
// remains independent of the zoom envelope and the eventual framing clamp.
// Sorted spans override the base settings from each start until the next span.
inline CameraPath buildCameraPath(const CameraPath& input, const CameraSettings& settings,
    const QVector<CameraSettingsSpan>& spans)
{
    using namespace camera_detail;
    if (input.isEmpty()) {
        return {};
    }
    const auto earlier = [](const CameraSample& a, const CameraSample& b) { return a.time < b.time; };
    CameraPath ordered = input;
    if (!std::is_sorted(ordered.cbegin(), ordered.cend(), earlier)) {
        std::stable_sort(ordered.begin(), ordered.end(), earlier);
    }
    CameraPath result;
    result.reserve(ordered.size());
    Tracker tracker{};
    QPointF previousCursor(.5, .5);
    bool pending = false;
    qint64 pendingSince = 0;
    QPointF firstDisplacement;
    double travel = 0;
    bool settlingAfterPan = false;
    qint64 quietSince = 0;
    QPointF quietAnchor;
    double catchup = 1;
    double minimumSettle = 0;
    const CameraSettings* active = &settings;
    auto span = spans.cbegin();
    const auto advance = [&](qint64 from, qint64 to) {
        if (from < to) {
            const double settle = std::max({1.0, active->settleMs * catchup, minimumSettle});
            tracker.advance(elapsed(from, to), settle, active->motionCurve);
        }
    };
    for (auto group = ordered.cbegin(); group != ordered.cend();) {
        auto chosen = group++;
        while (group != ordered.cend() && group->time == chosen->time) {
            // One result per timestamp: last priority sample, or last regular sample.
            if (group->priority || !chosen->priority) {
                chosen = group;
            }
            ++group;
        }
        auto sample = *chosen;
        sample.zoom = validZoom(sample.zoom);
        const QPointF cursor = unitPoint(sample.subject, previousCursor);
        if (result.isEmpty()) {
            while (span != spans.cend() && span->start <= sample.time) {
                active = &span->settings;
                ++span;
            }
            tracker.position = cursor;
            if (active->holdSafeArea) {
                const auto framing = unitPoint(active->framing);
                tracker.position = cameraAt(cursor, sample.zoom, *active).center
                    + (framing - QPointF(.5, .5)) / sample.zoom;
            }
            tracker.retarget(tracker.position);
        } else {
            qint64 from = result.constLast().time;
            while (span != spans.cend() && span->start <= sample.time) {
                advance(from, span->start);
                from = span->start;
                active = &span->settings;
                ++span;
            }
            advance(from, sample.time);
            if (active->holdSafeArea) {
                const auto framing = unitPoint(active->framing);
                const auto crop = cameraAt(tracker.target, sample.zoom, *active);
                const double radius = std::clamp(finiteOr(active->sensitivity, .35), .01, .45);
                const auto correction = safeAreaCorrection(crop.map(cursor) - framing, radius);
                const auto destination = clampCameraPose({crop.center + correction / sample.zoom, sample.zoom},
                    active->limitToSource);
                const auto movement = destination.center - crop.center;
                if (length(movement) < 1e-9) {
                    pending = false;
                } else {
                    if (!pending || QPointF::dotProduct(movement, firstDisplacement) <= 0) {
                        pending = true;
                        pendingSince = sample.time;
                        firstDisplacement = movement;
                    }
                    const double margin = std::clamp(finiteOr(active->edgeMargin, .13), 0.0, .5);
                    const double response = std::clamp(finiteOr(active->edgeResponse, .40), 0.0, 1.0);
                    const double urgency = response * edgeUrgency(cursor, tracker.position, sample.zoom,
                        margin, *active);
                    const double delay = std::max(0, active->confirmMs) * (1 - .25 * urgency);
                    if (sample.plannedFocus || elapsed(pendingSince, sample.time) >= delay) {
                        const auto target = destination.center + (framing - QPointF(.5, .5)) / sample.zoom;
                        // Long moves take proportionally longer to limit apparent speed at high zoom.
                        const double travelOnScreen = length(destination.center
                            - cameraAt(tracker.position, sample.zoom, *active).center) * sample.zoom;
                        minimumSettle = 3600 * travelOnScreen;
                        tracker.retarget(unitPoint(target));
                        pending = false;
                    }
                }
                previousCursor = cursor;
                sample.subject = tracker.position;
                result.append(sample);
                continue;
            }
            const QPointF displacement = cursor - tracker.target;
            const double distance = length(displacement);
            const double sensitivity = std::clamp(finiteOr(active->sensitivity, .12), 0.0, 1.0);
            const double margin = std::clamp(finiteOr(active->edgeMargin, .13), 0.0, .5);
            const double response = std::clamp(finiteOr(active->edgeResponse, 1.0), 0.0, 1.0);
            const double urgency = response * edgeUrgency(cursor, tracker.position, sample.zoom, margin, *active);
            // A source-space floor keeps subpixel/high-zoom jitter from chasing the crop.
            const double gate = std::max(.004, sensitivity * (1 - .5 * urgency) / sample.zoom);
            const auto takeTarget = [&] {
                tracker.retarget(cursor);
                catchup = 1 - .45 * urgency;
                settlingAfterPan = true;
                quietSince = sample.time;
                quietAnchor = cursor;
            };
            if (sample.priority && distance >= .5 * gate) {
                takeTarget();
                pending = false;
            } else if (distance < gate) {
                pending = false;
            } else {
                if (!pending || QPointF::dotProduct(displacement, firstDisplacement)
                        < .5 * distance * length(firstDisplacement)) {
                    pending = true;
                    pendingSince = sample.time;
                    firstDisplacement = displacement;
                    travel = distance;
                } else {
                    travel += std::max(0.0, length(cursor - previousCursor) - .25 * gate);
                }
                const double delay = std::max(0, active->confirmMs) * (1 - .72 * urgency);
                if (elapsed(pendingSince, sample.time) >= delay) {
                    if (distance >= .48 * travel) {
                        takeTarget();
                    }
                    pending = false;
                }
            }
            if (settlingAfterPan) {
                const double quietRadius = std::clamp(gate * .2, .002, .012);
                if (length(cursor - quietAnchor) > quietRadius) {
                    quietAnchor = cursor;
                    quietSince = sample.time;
                } else if (!pending && elapsed(quietSince, sample.time)
                            >= std::clamp(active->confirmMs, 45, 180)) {
                    // Only finish this move once. The idle camera still ignores tiny motion,
                    // but an accepted pan can settle at the true end of a longer gesture.
                    if (length(cursor - tracker.target) > quietRadius) {
                        tracker.retarget(cursor);
                    }
                    settlingAfterPan = false;
                }
            }
        }
        previousCursor = cursor;
        sample.subject = tracker.position;
        result.append(sample);
    }
    return result;
}

inline CameraPath buildCameraPath(const CameraPath& input, const CameraSettings& settings)
{
    return buildCameraPath(input, settings, {});
}

// Interpolate stabilized focus; hold endpoints outside the path and use the
// fallback only when no source samples exist.
inline QPointF cameraSubjectAt(const CameraPath& path, qint64 time, QPointF fallback)
{
    if (path.isEmpty()) {
        return fallback;
    }
    const auto right = std::lower_bound(path.cbegin(), path.cend(), time,
        [](const CameraSample& sample, qint64 t) { return sample.time < t; });
    if (right == path.cend()) {
        return path.constLast().subject;
    }
    if (right == path.cbegin() || right->time == time) {
        return right->subject;
    }
    const auto& left = *(right - 1);
    const double t = camera_detail::elapsed(left.time, time) / camera_detail::elapsed(left.time, right->time);
    return left.subject + (right->subject - left.subject) * t;
}

} // namespace hydrocap::gui::editor
