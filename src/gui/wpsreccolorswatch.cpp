#include "gui/wpsreccolorswatch.h"

#include <QColorDialog>
#include <QPushButton>
#include <QWidget>

namespace wpsrec::gui {

void applyColorSwatch(QPushButton* button, const QString& role, const QColor& color)
{
    if (button == nullptr) {
        return;
    }
    const QString name = color.name(QColor::HexRgb);
    button->setStyleSheet(
        QStringLiteral("QPushButton { background-color: %1; border: 1px solid #8a8a8a;"
                       " border-radius: 3px; }")
            .arg(name));
    const QString text = QObject::tr("%1：%2").arg(role, name);
    button->setToolTip(text);
    button->setAccessibleName(text);
}

QColor pickColor(const QColor& initial, QWidget* parent, const QString& title)
{
    return QColorDialog::getColor(initial, parent, title);
}

} // namespace wpsrec::gui
