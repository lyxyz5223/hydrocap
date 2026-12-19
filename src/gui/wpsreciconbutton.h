#pragma once

#include <QPushButton>
#include <QEvent>
#include <QSize>
#include <QString>
#include <QStyle>
#include <QToolButton>
#include <QWidget>

namespace wpsrec::gui {

/**
 * @brief 扁平按钮家族共用基类。
 *
 * 外观统一由应用级样式表（wpsrecguimain.cpp）定义：静态时完全透明、无边框；
 * 鼠标悬停时显示一块圆角填充；按下时加深；选中时显示主色底；不绘制任何边框。
 * 组件只负责给按钮打上样式属性（wpsrecFlat / wpsrecIcon / wpsrecDark），
 * 不在每个调用点重复写样式表。
 *
 * 深色背景上的工具条可调用 setDarkTone(true)，让悬停填充改用白色半透明、
 * 选中状态改用主色实底，保证浅色图标在深色底上清晰可见（悬浮录制条与标注
 * 工具条现在与主体一致使用浅色卡片，不再开启深色调）。
 *
 * 说明：全局样式表里的 `QPushButton { min-height: 28px; }` 会在 polish 时
 * 把 setFixedSize 设定的最小高度改写成 28（见 QStyleSheetStyle::setGeometry）。
 * 布局对带对齐方式的项按 sizeHint() 取尺寸，默认的 QPushButton::sizeHint
 * 只有图标加内边距的高度，于是 76x76 的录制按钮会变成 76x52 的长方形、
 * 38x38 的图标按钮会变成 38x36。这里按 setFixedSize 后的最大尺寸回报，
 * 方形图标按钮始终保持正方形。
 */
template <typename Button>
class WpsRecFlatButtonBase : public Button
{
public:
    explicit WpsRecFlatButtonBase(QWidget* parent = nullptr)
        : Button(parent)
    {
        this->setProperty("wpsrecFlat", true);
        this->setProperty("wpsrecDark", false);
        this->setCursor(this->isEnabled() ? Qt::PointingHandCursor : Qt::ArrowCursor);
        // 只有键盘 Tab 才获取焦点：点击按钮后不留下焦点底色，键盘用户仍有 Tab 焦点提示。
        this->setFocusPolicy(Qt::TabFocus);
    }

    /** @brief 切换浅色/深色工具条色调。 */
    void setDarkTone(bool dark)
    {
        if (this->property("wpsrecDark").toBool() == dark) {
            return;
        }
        this->setProperty("wpsrecDark", dark);
        if (QStyle* current = this->style()) {
            current->unpolish(this);
            current->polish(this);
        }
        this->update();
    }

    [[nodiscard]] bool darkTone() const
    {
        return this->property("wpsrecDark").toBool();
    }

    /** @brief 标记为"列表行开关"：勾选状态靠图标表达，不绘制主色底。 */
    void setRowToggle(bool on)
    {
        if (this->property("wpsrecRowToggle").toBool() == on) {
            return;
        }
        this->setProperty("wpsrecRowToggle", on);
        if (QStyle* current = this->style()) {
            current->unpolish(this);
            current->polish(this);
        }
        this->update();
    }

    QSize sizeHint() const override
    {
        const QSize fixed = this->maximumSize();
        return fixed.width() < QWIDGETSIZE_MAX && fixed.height() < QWIDGETSIZE_MAX
                   ? fixed
                   : Button::sizeHint();
    }

    QSize minimumSizeHint() const override { return sizeHint(); }

protected:
    void changeEvent(QEvent* event) override
    {
        if (event->type() == QEvent::EnabledChange) {
            // 禁用后不再手型光标，避免看起来还能点。
            this->setCursor(this->isEnabled() ? Qt::PointingHandCursor : Qt::ArrowCursor);
        }
        Button::changeEvent(event);
    }
};

/** @brief 图标按钮（QPushButton 底座，默认 34x34、图标 20px）。 */
class WpsRecIconButton : public WpsRecFlatButtonBase<QPushButton>
{
public:
    explicit WpsRecIconButton(QWidget* parent, int size = 34, int glyphSize = 20)
        : WpsRecFlatButtonBase<QPushButton>(parent)
    {
        this->setProperty("wpsrecIcon", true);
        this->setIconSize(QSize(glyphSize, glyphSize));
        this->setFixedSize(size, size);
    }
};

/** @brief 图标工具按钮（QToolButton 底座，保留 QToolButton 的开关/自动提升语义）。 */
class WpsRecIconToolButton : public WpsRecFlatButtonBase<QToolButton>
{
public:
    explicit WpsRecIconToolButton(QWidget* parent, int size = 34, int glyphSize = 20)
        : WpsRecFlatButtonBase<QToolButton>(parent)
    {
        this->setProperty("wpsrecIcon", true);
        this->setIconSize(QSize(glyphSize, glyphSize));
        this->setFixedSize(size, size);
    }
};

/** @brief 文字/图标文字按钮（QPushButton 底座）。 */
class WpsRecFlatButton final : public WpsRecFlatButtonBase<QPushButton>
{
public:
    explicit WpsRecFlatButton(QWidget* parent = nullptr)
        : WpsRecFlatButtonBase<QPushButton>(parent)
    {
    }

    WpsRecFlatButton(const QString& text, QWidget* parent = nullptr)
        : WpsRecFlatButtonBase<QPushButton>(parent)
    {
        this->setText(text);
    }
};

/** @brief 文字/图标文字工具按钮（QToolButton 底座）。 */
class WpsRecFlatToolButton final : public WpsRecFlatButtonBase<QToolButton>
{
public:
    explicit WpsRecFlatToolButton(QWidget* parent = nullptr)
        : WpsRecFlatButtonBase<QToolButton>(parent)
    {
    }
};

} // namespace wpsrec::gui
