#include "gui/hydrocapwindowpickerdialog.h"

#include "gui/hydrocapicons.h"
#include "gui/hydrocapiconbutton.h"
#include "gui/hydrocapwindowcandidates.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVariant>
#include <QVBoxLayout>

namespace hydrocap::gui {

HydrocapWindowPickerDialog::HydrocapWindowPickerDialog(QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(tr("选择录制窗口"));
    resize(620, 460);

    auto* root = new QVBoxLayout(this);
    auto* hint = new QLabel(
        tr("请从列表中选择窗口；也可点击「点击选择…」后将鼠标移至目标窗口并单击。"), this);
    hint->setWordWrap(true);
    root->addWidget(hint);

    m_list = new QListWidget(this);
    m_list->setObjectName(QStringLiteral("windowPickerList"));
    m_list->setAlternatingRowColors(true);
    m_list->setToolTip(tr("双击一项直接确认"));
    root->addWidget(m_list, 1);

    m_hideCurrentCheck = new QCheckBox(tr("隐藏本程序窗口"), this);
    m_hideCurrentCheck->setObjectName(QStringLiteral("windowPickerHideCurrentCheck"));
    m_hideCurrentCheck->setToolTip(
        tr("勾选后先隐藏本程序窗口，以便选择其后的窗口；对列表和「点击选择…」均生效"));
    root->addWidget(m_hideCurrentCheck);

    auto* bottom = new QHBoxLayout();
    auto* refresh = new HydrocapFlatButton(tr("刷新"), this);
    refresh->setObjectName(QStringLiteral("windowPickerRefreshButton"));
    refresh->setIcon(icon(HydrocapIcon::Refresh));
    auto* clickPick = new HydrocapFlatButton(tr("点击选择…"), this);
    clickPick->setObjectName(QStringLiteral("windowPickerClickPickButton"));
    clickPick->setToolTip(tr("将鼠标移至目标窗口并单击选中；按 Esc 取消"));
    clickPick->setIcon(icon(HydrocapIcon::Crop));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttons->setObjectName(QStringLiteral("windowPickerButtons"));
    m_ok = buttons->button(QDialogButtonBox::Ok);
    m_ok->setObjectName(QStringLiteral("windowPickerOkButton"));
    m_ok->setText(tr("选择"));
    m_ok->setEnabled(false);
    bottom->addWidget(refresh);
    bottom->addWidget(clickPick);
    bottom->addStretch(1);
    bottom->addWidget(buttons);
    root->addLayout(bottom);

    connect(refresh, &QPushButton::clicked, this, &HydrocapWindowPickerDialog::reload);
    connect(clickPick, &QPushButton::clicked, this,
            &HydrocapWindowPickerDialog::clickPickRequested);
    connect(m_hideCurrentCheck, &QCheckBox::toggled, this,
            &HydrocapWindowPickerDialog::hideCurrentChanged);
    connect(m_list, &QListWidget::itemSelectionChanged, this, [this] {
        m_ok->setEnabled(selectedHandle() != 0);
    });
    connect(m_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        if (item != nullptr && selectedHandle() != 0) {
            accept();
        }
    });
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    reload();
}

quintptr HydrocapWindowPickerDialog::selectedHandle() const
{
    if (m_list == nullptr) {
        return 0;
    }
    const QListWidgetItem* item = m_list->currentItem();
    return item != nullptr ? item->data(Qt::UserRole).toULongLong() : 0;
}

void HydrocapWindowPickerDialog::setHideCurrentWindow(bool hide)
{
    if (m_hideCurrentCheck == nullptr) {
        return;
    }
    const QSignalBlocker blocker(m_hideCurrentCheck);
    m_hideCurrentCheck->setChecked(hide);
}

bool HydrocapWindowPickerDialog::hideCurrentWindow() const
{
    return m_hideCurrentCheck != nullptr && m_hideCurrentCheck->isChecked();
}

void HydrocapWindowPickerDialog::reload()
{
    m_list->clear();

    for (const HydrocapWindowCandidate& candidate : enumerateWindowCandidates()) {
        QString text = candidate.title;
        if (!candidate.process.isEmpty()) {
            text += tr("  ·  %1").arg(candidate.process);
        }
        if (candidate.minimized) {
            text += tr("  （最小化）");
        }
        auto* item = new QListWidgetItem(icon(HydrocapIcon::Video), text, m_list);
        item->setData(Qt::UserRole, QVariant::fromValue<qulonglong>(candidate.handle));
        item->setToolTip(text);
    }

    if (m_list->count() == 0) {
        auto* empty = new QListWidgetItem(tr("暂无可选择的窗口"), m_list);
        empty->setFlags(Qt::NoItemFlags);
    }
    m_ok->setEnabled(false);
}

} // namespace hydrocap::gui
