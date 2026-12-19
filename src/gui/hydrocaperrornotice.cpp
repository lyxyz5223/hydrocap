#include "hydrocaperrornotice.h"
#include "hydrocapiconbutton.h"

#include "hydrocapicons.h"

#include <QAbstractAnimation>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QDebug>
#include <QDialog>
#include <QEvent>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QParallelAnimationGroup>
#include <QPlainTextEdit>
#include <QPropertyAnimation>
#include <QScreen>
#include <QShortcut>
#include <QTextDocument>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>

#include <algorithm>

namespace hydrocap::gui {
namespace {

/** @brief 模态错误卡片：正文必须可选中，测试也依赖它的 hydrocapErrorMessage。 */
class ErrorCard final : public QFrame
{
public:
    explicit ErrorCard(QWidget* parent) : QFrame(parent)
    {
        setObjectName(QStringLiteral("hydrocapErrorNotice"));
        setFrameShape(QFrame::StyledPanel);
        setAutoFillBackground(true);
        auto* layout = new QVBoxLayout(this);
        auto* header = new QHBoxLayout;
        auto* warning = new QLabel(this);
        const qreal dpr = devicePixelRatioF();
        warning->setPixmap(icon(HydrocapIcon::Warning).pixmap(QSize(20, 20), dpr));
        warning->setFixedSize(20, 20);
        title = new QLabel(this);
        title->setTextFormat(Qt::PlainText);
        title->setWordWrap(true);
        QFont font = title->font();
        font.setBold(true);
        title->setFont(font);
        auto* dismiss = new HydrocapIconToolButton(this, 26, 16);
        dismiss->setAutoRaise(true);
        dismiss->setIcon(icon(HydrocapIcon::Close));
        dismiss->setAccessibleName(tr("关闭错误提示"));
        dismiss->setToolTip(dismiss->accessibleName());
        header->addWidget(warning, 0, Qt::AlignTop);
        header->addWidget(title, 1);
        header->addWidget(dismiss, 0, Qt::AlignTop);
        layout->addLayout(header);
        body = new QPlainTextEdit(this);
        body->setObjectName(QStringLiteral("hydrocapErrorMessage"));
        body->setReadOnly(true);
        body->setFrameShape(QFrame::NoFrame);
        body->setTabChangesFocus(true);
        body->setAccessibleName(tr("错误详情"));
        layout->addWidget(body);
        setStyleSheet(QStringLiteral(
            "QFrame#hydrocapErrorNotice { border: 1px solid palette(mid); border-radius: 6px; }"));
        connect(dismiss, &QToolButton::clicked, this, [this] { window()->close(); });
    }

    void setMessage(const QString& heading, const QString& message)
    {
        title->setText(heading);
        body->setPlainText(message);
        resizeCard();
    }

private:
    void resizeCard()
    {
        const int width = std::clamp(parentWidget()->width() - 24, 180, 440);
        setFixedWidth(width);
        // 让卡片按内容收缩，长错误最多显示约 8 行再滚动，而不是固定的 90px 空白框。
        const int lineHeight = std::max(1, body->fontMetrics().lineSpacing());
        const int lines = std::clamp(int(body->document()->size().height()) + 1, 2, 8);
        body->setFixedHeight(lines * lineHeight + 12);
        adjustSize();
    }

    QLabel* title;
    QPlainTextEdit* body;
};

/**
 * @brief 非模态错误提示条：窗口顶部居中的单行小条，显示和关闭都带淡入淡出与滑动动画。
 *
 * 宿主窗口较矮（悬浮工具栏）时仍改为独立的 Qt::Tool 小窗，位置贴在宿主上方或下方，
 * 否则会被宿主裁掉。同一宿主只保留一条，新消息直接更新内容并重新计时。
 */
class ErrorStrip final : public QFrame
{
public:
    explicit ErrorStrip(QWidget* host) : QFrame(host), m_host(host)
    {
        setObjectName(QStringLiteral("hydrocapErrorStrip"));
        m_floating = host->height() < 180;
        if (m_floating) {
            setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
            setAttribute(Qt::WA_ShowWithoutActivating);
            setAttribute(Qt::WA_TranslucentBackground);
            setFocusPolicy(Qt::NoFocus);
        }
        auto* layout = new QHBoxLayout(this);
        layout->setContentsMargins(12, 0, 6, 0);
        layout->setSpacing(8);
        m_icon = new QLabel(this);
        m_icon->setObjectName(QStringLiteral("hydrocapErrorIcon"));
        m_icon->setFixedSize(16, 16);
        m_label = new QLabel(this);
        m_label->setObjectName(QStringLiteral("hydrocapErrorText"));
        m_label->setTextFormat(Qt::PlainText);
        m_label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        m_label->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
        m_label->setContextMenuPolicy(Qt::CustomContextMenu);
        m_label->installEventFilter(this);
        m_copy = new HydrocapIconToolButton(this, 24, 14);
        m_copy->setObjectName(QStringLiteral("hydrocapErrorCopy"));
        m_copy->setAutoRaise(true);
        m_copy->setIcon(icon(HydrocapIcon::Copy));
        m_copy->setAccessibleName(tr("复制消息"));
        m_copy->setToolTip(m_copy->accessibleName());
        m_toggle = new HydrocapIconToolButton(this, 24, 14);
        m_toggle->setObjectName(QStringLiteral("hydrocapErrorToggle"));
        m_toggle->setAutoRaise(true);
        m_toggle->setIcon(icon(HydrocapIcon::ChevronDown));
        m_toggle->setAccessibleName(tr("展开完整消息"));
        m_toggle->setToolTip(m_toggle->accessibleName());
        m_toggle->hide();
        m_close = new HydrocapIconToolButton(this, 24, 14);
        m_close->setAutoRaise(true);
        m_close->setIcon(icon(HydrocapIcon::Close));
        m_close->setAccessibleName(tr("关闭错误提示"));
        m_close->setToolTip(m_close->accessibleName());
        // 展开箭头放在警告图标左侧：先切换展开/收起，再看提示内容。
        layout->addWidget(m_toggle, 0, Qt::AlignVCenter);
        layout->addWidget(m_icon, 0, Qt::AlignVCenter);
        layout->addWidget(m_label, 1);
        layout->addWidget(m_copy, 0, Qt::AlignVCenter);
        layout->addWidget(m_close, 0, Qt::AlignVCenter);
        m_effect = new QGraphicsOpacityEffect(this);
        m_effect->setOpacity(0.0);
        setGraphicsEffect(m_effect);
        setFixedHeight(36);
        m_timer.setSingleShot(true);
        connect(&m_timer, &QTimer::timeout, this, [this] { hideAnimated(); });
        connect(m_copy, &QToolButton::clicked, this, [this] { copyMessage(); });
        connect(m_toggle, &QToolButton::clicked, this, [this] { toggleExpanded(); });
        connect(m_label, &QLabel::customContextMenuRequested, this,
                [this](const QPoint& position) { showTextMenu(position); });
        connect(m_close, &QToolButton::clicked, this, [this] { hideAnimated(); });
        auto* copyShortcut = new QShortcut(QKeySequence::Copy, this);
        copyShortcut->setContext(Qt::WidgetWithChildrenShortcut);
        connect(copyShortcut, &QShortcut::activated, this, [this] { copyMessage(); });
        m_host->installEventFilter(this);
    }

    void showMessage(const QString& heading, const QString& message)
    {
        QString text;
        if (heading.isEmpty()) {
            text = message;
        } else if (message.isEmpty()) {
            text = heading;
        } else {
            text = heading + QStringLiteral("：") + message;
        }
        // 单行消息条：换行和连续空白压成一个空格。
        m_fullText = text.simplified();
        m_summary = m_fullText;
        m_hasDetails = false;
        setMessageProperties(heading, message);
        present();
    }

    void showDetails(const QString& summary, const QString& details)
    {
        m_summary = summary.simplified();
        m_fullText = m_summary;
        if (!details.isEmpty()) {
            m_fullText += QStringLiteral("\n\n") + details;
        }
        m_hasDetails = !details.isEmpty();
        setMessageProperties(summary, details);
        present();
    }

    void setMessageProperties(const QString& heading, const QString& message)
    {
        m_expanded = false;
        // 给自动化测试/无障碍工具保留原文（消息条上的文字会被省略号截断）。
        setProperty("hydrocapErrorTitle", heading);
        setProperty("hydrocapErrorMessage", message);
        setAccessibleName(m_fullText);
    }

    void present()
    {
        const bool dark = palette().window().color().lightness() < 128;
        const QColor warningColor = dark ? QColor(255, 180, 92) : QColor(192, 57, 43);
        m_icon->setPixmap(icon(HydrocapIcon::Warning, warningColor).pixmap(QSize(16, 16), devicePixelRatioF()));
        layoutSize();
        m_target = targetPosition();
        if (isVisible()) {
            move(m_target);
            m_effect->setOpacity(1.0);
            m_timer.start(12000);
            return;
        }
        move(m_target - QPoint(0, 10));
        m_effect->setOpacity(0.0);
        show();
        raise();
        animate(true);
        m_timer.start(12000);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        QColor background = palette().window().color();
        if (background.lightness() < 128) {
            background = background.lighter(128);
        } else {
            background = background.darker(106);
        }
        if (isWindow()) {
            background.setAlpha(240);
        }
        painter.setPen(Qt::NoPen);
        painter.setBrush(background);
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 9.0, 9.0);
    }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (watched == m_label) {
            if (event->type() == QEvent::MouseButtonRelease && !m_expanded
                && (m_truncated || m_hasDetails)) {
                auto* release = static_cast<QMouseEvent*>(event);
                if (release->button() == Qt::LeftButton) {
                    toggleExpanded();
                    return true;
                }
            }
            return QFrame::eventFilter(watched, event);
        }
        if (watched == m_host) {
            if (event->type() == QEvent::Resize) {
                layoutSize();
                m_target = targetPosition();
                if (isVisible()) {
                    move(m_target);
                }
            } else if (event->type() == QEvent::Hide) {
                stopAnimation();
                m_timer.stop();
                hide();
            }
        }
        return QFrame::eventFilter(watched, event);
    }

private:
    void toggleExpanded()
    {
        if (!m_truncated && !m_expanded && !m_hasDetails) {
            return;
        }
        m_expanded = !m_expanded;
        layoutSize();
        m_target = targetPosition();
        stopAnimation();
        move(m_target);
        m_effect->setOpacity(1.0);
        raise();
        m_timer.start(12000);
    }

    void copyMessage()
    {
        QApplication::clipboard()->setText(m_fullText);
        QToolTip::showText(m_copy->mapToGlobal(QPoint(m_copy->width() / 2, m_copy->height())),
                           tr("已复制"), m_copy, QRect(), 1500);
    }

    void showTextMenu(const QPoint& position)
    {
        QMenu menu(this);
        QAction* copy = menu.addAction(icon(HydrocapIcon::Copy), tr("复制消息"));
        QAction* toggle = nullptr;
        if (m_truncated || m_expanded || m_hasDetails) {
            toggle = menu.addAction(m_expanded ? tr("收起消息") : tr("展开完整消息"));
        }
        QAction* chosen = menu.exec(m_label->mapToGlobal(position));
        if (chosen == copy) {
            copyMessage();
        } else if (toggle != nullptr && chosen == toggle) {
            toggleExpanded();
        }
    }

    void layoutSize()
    {
        const QFontMetrics metrics = m_label->fontMetrics();
        const int hostWidth = m_host->width();
        const int maxWidth = std::max(200, m_floating ? 560 : std::min(640, hostWidth - 32));
        // 左边距 12 + 右边距 6 + 图标 16 + 复制 24 + 关闭 24 + 3 个间距 24。
        const int baseChrome = 12 + 6 + 16 + 24 + 24 + 8 * 3;
        // 展开按钮 24 + 一个间距 8。
        const int toggleChrome = 24 + 8;
        const int summaryWidth = metrics.horizontalAdvance(m_summary);
        // 判定是否被省略必须和 QLabel 实际绘制时用的文本宽度算法一致：
        // horizontalAdvance 不参与字距调整/整形，和 elidedText（QTextLayout）可能差一两个像素；
        // 那样会出现"已经显示省略号，但按宽度判定却认为放得下、于是不显示展开按钮"。
        // 所以先按实际可用的宽度试省略一次，以它的结果为准。
        int collapsedWidth = 0;
        if (m_hasDetails) {
            // 有完整内容时一定显示展开按钮：按按钮占位后的宽度判断摘要是否还需省略。
            collapsedWidth = std::clamp(summaryWidth + baseChrome + toggleChrome, 200, maxWidth);
            const int labelWidth = std::max(20, collapsedWidth - baseChrome - toggleChrome);
            m_truncated = metrics.elidedText(m_summary, Qt::ElideRight, labelWidth) != m_summary;
        } else {
            const int attemptWidth = std::clamp(summaryWidth + baseChrome, 200, maxWidth);
            const int attemptLabelWidth = std::max(20, attemptWidth - baseChrome);
            m_truncated = metrics.elidedText(m_summary, Qt::ElideRight, attemptLabelWidth) != m_summary;
            collapsedWidth = m_truncated ? maxWidth : attemptWidth;
        }
        const bool toggleShown = m_truncated || m_expanded || m_hasDetails;
        m_toggle->setVisible(toggleShown);
        m_toggle->setIcon(icon(m_expanded ? HydrocapIcon::ChevronUp : HydrocapIcon::ChevronDown));
        m_toggle->setAccessibleName(m_expanded ? tr("收起消息") : tr("展开完整消息"));
        m_toggle->setToolTip(m_toggle->accessibleName());
        const int chrome = baseChrome + (toggleShown ? toggleChrome : 0);
        const int width = m_expanded ? maxWidth : collapsedWidth;
        setFixedWidth(width);
        const int labelWidth = std::max(20, width - chrome);
        m_label->setToolTip(m_fullText);
        if (m_expanded) {
            m_label->setWordWrap(true);
            m_label->setAlignment(Qt::AlignTop | Qt::AlignLeft);
            m_label->setTextInteractionFlags(Qt::TextSelectableByMouse
                                             | Qt::TextSelectableByKeyboard);
            m_label->setCursor(Qt::IBeamCursor);
            m_label->setText(m_fullText);
            layout()->setContentsMargins(12, 8, 6, 8);
            const int textHeight = std::max(metrics.lineSpacing(), m_label->heightForWidth(labelWidth));
            setFixedHeight(std::max(36, textHeight + 16));
        } else {
            m_label->setWordWrap(false);
            m_label->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
            m_label->setTextInteractionFlags(Qt::NoTextInteraction);
            m_label->setCursor(m_truncated || m_hasDetails ? Qt::PointingHandCursor
                                                           : Qt::ArrowCursor);
            m_label->setText(metrics.elidedText(m_summary, Qt::ElideRight, labelWidth));
            layout()->setContentsMargins(12, 0, 6, 0);
            setFixedHeight(36);
        }
    }

    QPoint targetPosition() const
    {
        if (m_floating) {
            const QScreen* screen = m_host->screen();
            const QRect available = screen != nullptr ? screen->availableGeometry()
                                                      : QRect(0, 0, 1920, 1080);
            QPoint position = m_host->mapToGlobal(QPoint((m_host->width() - width()) / 2,
                                                         -height() - 8));
            if (position.y() < available.top()) {
                position.setY(m_host->mapToGlobal(QPoint(0, m_host->height() + 8)).y());
            }
            position.setX(std::clamp(position.x(), available.left(),
                                     std::max(available.left(), available.right() - width() + 1)));
            return position;
        }
        return QPoint(std::max(0, (m_host->width() - width()) / 2), 10);
    }

    void animate(bool entering)
    {
        stopAnimation();
        auto* group = new QParallelAnimationGroup(this);
        auto* fade = new QPropertyAnimation(m_effect, "opacity", group);
        fade->setDuration(entering ? 180 : 140);
        fade->setStartValue(m_effect->opacity());
        fade->setEndValue(entering ? 1.0 : 0.0);
        fade->setEasingCurve(QEasingCurve::OutCubic);
        auto* slide = new QPropertyAnimation(this, "pos", group);
        slide->setDuration(entering ? 200 : 150);
        slide->setStartValue(pos());
        slide->setEndValue(entering ? m_target : m_target - QPoint(0, 8));
        slide->setEasingCurve(QEasingCurve::OutCubic);
        m_animation = group;
        connect(group, &QParallelAnimationGroup::finished, this, [this, group, entering] {
            if (m_animation == group) {
                m_animation = nullptr;
                if (!entering) {
                    hide();
                }
            }
            group->deleteLater();
        });
        group->start();
    }

    void stopAnimation()
    {
        if (m_animation != nullptr) {
            m_animation->stop();
            m_animation->deleteLater();
            m_animation = nullptr;
        }
    }

    void hideAnimated()
    {
        if (!isVisible()) {
            return;
        }
        m_timer.stop();
        animate(false);
    }

    QWidget* m_host;
    QLabel* m_icon;
    QLabel* m_label;
    HydrocapIconToolButton* m_copy;
    HydrocapIconToolButton* m_toggle;
    HydrocapIconToolButton* m_close;
    QGraphicsOpacityEffect* m_effect;
    QAbstractAnimation* m_animation{nullptr};
    QTimer m_timer;
    QString m_fullText;
    QString m_summary;
    QPoint m_target;
    bool m_floating{false};
    bool m_expanded{false};
    bool m_truncated{false};
    bool m_hasDetails{false};
};

} // namespace

namespace {

ErrorStrip* stripForHost(QWidget* host)
{
    auto* strip = static_cast<ErrorStrip*>(
        host->findChild<QFrame*>(QStringLiteral("hydrocapErrorStrip"), Qt::FindDirectChildrenOnly));
    return strip != nullptr ? strip : new ErrorStrip(host);
}

QWidget* noticeHost(QWidget* parent)
{
    QWidget* host = parent != nullptr ? parent->window() : nullptr;
    if (host == nullptr) {
        host = QApplication::activeWindow();
    }
    return host;
}

} // namespace

void showErrorNotice(QWidget* parent, const QString& title, const QString& message)
{
    QWidget* host = noticeHost(parent);
    if (host == nullptr) {
        // 没有可依附的窗口时不弹模态框，至少通过标准输出留下错误。
        qWarning("hydrocap: %s: %s", qUtf8Printable(title), qUtf8Printable(message));
        return;
    }
    stripForHost(host)->showMessage(title, message);
}

void showExpandableErrorNotice(QWidget* parent, const QString& summary, const QString& details)
{
    QWidget* host = noticeHost(parent);
    if (host == nullptr) {
        qWarning("hydrocap: %s", qUtf8Printable(summary));
        return;
    }
    stripForHost(host)->showDetails(summary, details);
}

void showBlockingErrorNotice(QWidget* parent, const QString& title, const QString& message)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(title);
    dialog.resize(464, 160);
    auto* layout = new QVBoxLayout(&dialog);
    auto* card = new ErrorCard(&dialog);
    card->setMessage(title, message);
    layout->addWidget(card);
    dialog.exec();
}

} // namespace hydrocap::gui
