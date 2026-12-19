#pragma once

#include <QComboBox>
#include <QWheelEvent>

namespace hydrocap::gui {

class HydrocapComboBox : public QComboBox
{
public:
    explicit HydrocapComboBox(QWidget* parent = nullptr) : QComboBox(parent)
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

} // namespace hydrocap::gui
