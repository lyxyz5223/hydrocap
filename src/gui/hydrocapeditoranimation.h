#pragma once

#include <QPointF>
#include <QVector>

#include <algorithm>
#include <array>

namespace hydrocap::gui::editor {

enum class Curve { Linear, Smooth, EaseIn, EaseOut, Hold, Bezier };
enum class Property { X, Y, Scale, Radius, Opacity, Count };

struct Keyframe {
    qint64 time{0}; // Milliseconds relative to the effect start; hidden keys survive trimming.
    double value{0};
    Curve curve{Curve::Smooth}; // Interpolation from this key to the next.
    QPointF first{0.33, 0.0};
    QPointF second{0.67, 1.0};
};

using Channel = QVector<Keyframe>;
using Channels = std::array<Channel, static_cast<int>(Property::Count)>;

inline auto findKey(const Channel& keys, qint64 time)
{
    return std::lower_bound(keys.cbegin(), keys.cend(), time,
        [](const Keyframe& key, qint64 t) { return key.time < t; });
}

inline void putKey(Channel& keys, const Keyframe& key)
{
    const auto index = findKey(keys, key.time) - keys.cbegin();
    if (index < keys.size() && keys[index].time == key.time) {
        keys[index] = key;
    } else {
        keys.insert(index, key);
    }
}

inline double cubic(double a, double b, double t)
{
    const double s = 1 - t;
    return 3 * s * s * t * a + 3 * s * t * t * b + t * t * t;
}

inline double progress(const Keyframe& key, double t)
{
    t = std::clamp(t, 0.0, 1.0);
    switch (key.curve) {
    case Curve::Linear: return t;
    case Curve::Smooth: return t * t * (3 - 2 * t);
    case Curve::EaseIn: return t * t * t;
    case Curve::EaseOut: return 1 - (1 - t) * (1 - t) * (1 - t);
    case Curve::Hold: return t < 1 ? 0 : 1;
    case Curve::Bezier: {
        if (t == 0 || t == 1) {
            return t;
        }
        // The handles' X coordinates are ordered by the editor, so time is monotonic.
        double lo = 0;
        double hi = 1;
        for (int i = 0; i < 20; ++i) {
            const double m = (lo + hi) / 2;
            if (cubic(key.first.x(), key.second.x(), m) < t) {
                lo = m;
            } else {
                hi = m;
            }
        }
        return cubic(key.first.y(), key.second.y(), (lo + hi) / 2);
    }
    }
    return t;
}

inline double valueAt(const Channel& keys, qint64 time, double base)
{
    const auto right = findKey(keys, time);
    if (right == keys.cend()) {
        return keys.isEmpty() ? base : keys.back().value;
    }
    if (right == keys.cbegin() || right->time == time) {
        return right->value;
    }
    const auto& left = *(right - 1);
    return left.value + (right->value - left.value)
        * progress(left, (time - left.time) / double(right->time - left.time));
}

inline void setValue(Channel& keys, qint64 time, double value)
{
    const auto key = findKey(keys, time);
    if (key != keys.cend() && key->time == time) {
        auto replacement = *key;
        replacement.value = value;
        putKey(keys, replacement);
    } else {
        putKey(keys, Keyframe{time, value});
    }
}

inline void rebase(Channels& channels, qint64 delta)
{
    for (auto& channel : channels) {
        for (auto& key : channel) {
            key.time -= delta;
        }
    }
}

} // namespace hydrocap::gui::editor
