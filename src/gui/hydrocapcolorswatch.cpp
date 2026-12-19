#include "gui/hydrocapcolorswatch.h"

#include <QColorDialog>
#include <QPushButton>
#include <QWidget>

namespace hydrocap::gui {

void applyColorSwatch(QPushButton* button, const QString& role, const QColor& color)
{
    if (button == nullptr) {
        return;
    }
    const QString name = color.name(QColor::HexRgb);
    button->setStyleSheet(
        QStringLiteral("QPushButton { background-color: %1; border: 2px solid transparent;"
                       " border-radius: 4px; padding: 0px; }"
                       "QPushButton:hover { background-color: %1; border-color: palette(highlight); }"
                       "QPushButton:pressed { background-color: %1; }")
            .arg(name));
    const QString text = QObject::tr("%1：%2").arg(role, name);
    button->setToolTip(text);
    button->setAccessibleName(text);
}

QColor pickColor(const QColor& initial, QWidget* parent, const QString& title)
{
    return QColorDialog::getColor(initial, parent, title);
}

} // namespace hydrocap::gui
