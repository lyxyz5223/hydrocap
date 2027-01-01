#pragma once

/**
 * @file hydrocapeditorrenderer.h
 * @brief 剪辑器特效姿态计算、镜头路径求解与单帧渲染（结构拆分自 hydrocapeditorwindow.cpp）。
 */

#include "gui/hydrocapeditormodel.h"

#include <QImage>
#include <QPointF>
#include <QSize>
#include <QString>

#include <memory>

namespace hydrocap::gui::editor {

struct EffectClick {
    QPointF point{.5, .5};
    qint64 age{-1};
    bool hasEvents{false};
};

struct EffectPose {
    QPointF center;
    double zoom;
    double radius;
    double mix;
    double opacity;
    double inputWeight;
};

const Effect* connectedEffect(const Project& project, const Effect& effect, bool previous);
double effectMix(const Effect& effect, qint64 time, const Effect* previous, const Effect* next);
QPointF clickedPoint(const Project& project, const Effect& effect, qint64 time,
                     EffectClick& result);
QPointF rawCursorPoint(const Project& project, const Effect& effect, qint64 sampleTime);
QPointF cursorPoint(const Project& project, const Effect& effect, qint64 time);
bool keyEventAge(const Project& project, const Effect& effect, qint64 time,
                 qint64& age, qint64& visibleMs, QString& label);
QPointF effectAnchor(const Project& project, const Effect& original, qint64 time);
EffectPose effectPose(const Project& project, const Effect& effect, qint64 time);
std::shared_ptr<const CameraPath> cameraPath(const Project& project, const Effect& effect);
QPointF cameraFocus(const Project& project, const Effect& effect, qint64 time);
QPointF cameraSubject(const Project& project, const Effect& effect, qint64 time);
CameraPose blendCamera(CameraPose from, const CameraPose& to, double weight);
double cameraEnvelope(const Effect& effect, qint64 time, bool previous, bool next);
CameraPose cameraView(const Project& project, qint64 time);
QImage renderFrame(const QImage& source, const Project& project, qint64 time, const QSize& size);

} // namespace hydrocap::gui::editor
