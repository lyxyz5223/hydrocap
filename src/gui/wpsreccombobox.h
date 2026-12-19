#pragma once

#include <QComboBox>
#include <QWheelEvent>

namespace wpsrec::gui {

class WpsRecComboBox : public QComboBox
{
public:
    explicit WpsRecComboBox(QWidget* parent = nullptr) : QComboBox(parent)
    {
        setFocusPolicy(Qt::StrongFocus);
    }

protected:
    void wheelEvent(QWheelEvent* event) override
    {
        if (hasFocus()) {
            QComboBox::wheelEvent(event);
        } else {
            event->ignore();
        }
    }
};

} // namespace wpsrec::gui
