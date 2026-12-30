#pragma once

/**
 * @file hydrocapeditorrenderer.h
 * @brief 剪辑单帧合成与 7 种特效（缩放/聚焦/按键/马赛克/闪光/标注/摄像机）渲染。
 */

#include "gui/hydrocapeditormodel.h"

#include <QImage>
#include <QPointF>
#include <QSize>
#include <QString>

#include <memory>

namespace hydrocap::gui::editor {

struct EffectClick {
    QPointF point{0.5, 0.5};
    qint64 age{-1};
    bool hasEvents{false};
};

struct EffectPose {
    QPointF center{0.5, 0.5};
    double zoom{1.0};
    double radius{0.14};
    double mix{1.0};
    double opacity{1.0};
    double inputWeight{1.0};
};

[[nodiscard]] const Effect* connectedEffect(const Project& project, const Effect& effect, bool previous);
[[nodiscard]] double effectMix(const Effect& effect, qint64 time, const Effect* previous, const Effect* next);
QPointF clickedPoint(const Project& project, const Effect& effect, qint64 time, EffectClick& result);
[[nodiscard]] QPointF rawCursorPoint(const Project& project, const Effect& effect, qint64 sampleTime);
[[nodiscard]] QPointF cursorPoint(const Project& project, const Effect& effect, qint64 time);
[[nodiscard]] bool keyEventAge(const Project& project, const Effect& effect, qint64 time,
                               qint64& age, qint64& visibleMs, QString& label);
[[nodiscard]] QPointF effectAnchor(const Project& project, const Effect& original, qint64 time);
[[nodiscard]] EffectPose effectPose(const Project& project, const Effect& effect, qint64 time);
[[nodiscard]] std::shared_ptr<const CameraPath> cameraPath(const Project& project, const Effect& effect);
[[nodiscard]] QPointF cameraFocus(const Project& project, const Effect& effect, qint64 time);
[[nodiscard]] QPointF cameraSubject(const Project& project, const Effect& effect, qint64 time);
[[nodiscard]] CameraPose blendCamera(CameraPose from, const CameraPose& to, double weight);
[[nodiscard]] double cameraEnvelope(const Effect& effect, qint64 time, bool previous, bool next);
[[nodiscard]] CameraPose cameraView(const Project& project, qint64 time);
[[nodiscard]] QImage renderFrame(const QImage& source, const Project& project, qint64 time,
                                 const QSize& size);

} // namespace hydrocap::gui::editor
