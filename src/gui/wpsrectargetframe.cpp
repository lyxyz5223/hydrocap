#include "gui/wpsrectargetframe.h"

#include <QPainter>
#include <QPen>

namespace wpsrec::gui {

QColor targetFrameColor() noexcept
{
    return QColor(255, 196, 0);
}

void paintTargetFrame(QPainter& painter, const QRect& target)
{
    if (target.isEmpty()) {
        return;
    }
    painter.save();
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(targetFrameColor(), 2, Qt::DashLine));
    painter.drawRect(target.adjusted(1, 1, -1, -1));
    painter.restore();
}

} // namespace wpsrec::gui
