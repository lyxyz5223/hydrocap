#pragma once

#include <QAbstractButton>
#include <QButtonGroup>
#include <QHBoxLayout>

#include <initializer_list>

namespace hydrocap::gui {

class HydrocapSegmentedButtons final : public QWidget
{
public:
    enum class Mode { Actions, Exclusive };

    HydrocapSegmentedButtons(QWidget* parent, std::initializer_list<QAbstractButton*> buttons,
                           Mode mode = Mode::Actions)
        : QWidget(parent)
    {
        auto* row = new QHBoxLayout(this);
        row->setContentsMargins(0, 0, 0, 0);
        // 扁平按钮的圆角悬停底之间留一点空隙，几组按钮并排时不会连成一片。
        row->setSpacing(2);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);

        // 不再给每个按钮内联样式表：外观统一由应用级样式表按 hydrocapFlat 属性定义，
        // 这里只负责排布和互斥选中（Mode::Exclusive）的按钮组。
        QButtonGroup* choices = nullptr;
        if (mode == Mode::Exclusive) {
            choices = new QButtonGroup(this);
        }
        for (auto* button : buttons) {
            row->addWidget(button);
            if (choices != nullptr) {
                button->setCheckable(true);
                choices->addButton(button);
            }
        }
        if (choices != nullptr && choices->checkedButton() == nullptr && buttons.size() > 0) {
            (*buttons.begin())->setChecked(true);
        }
    }
};

} // namespace hydrocap::gui
