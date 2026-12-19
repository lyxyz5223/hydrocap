#include "gui/hydrocapresolutionrow.h"

#include "gui/hydrocapsettings.h"

#include "hydrocapcombobox.h"
#include <QHBoxLayout>
#include <QLabel>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVariant>

namespace hydrocap::gui {
namespace {

/** @brief "自定义"在预设下拉里的下标（最后一项）。 */
constexpr int kCustomIndex = static_cast<int>(g_resolutionPresets.size());

} // namespace

HydrocapResolutionRow::HydrocapResolutionRow(QWidget* parent)
    : QWidget(parent)
{
    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(6);

    m_presetCombo = new HydrocapComboBox(this);
    m_presetCombo->setObjectName(QStringLiteral("resolutionCombo"));
    for (const HydrocapResolutionPreset& preset : g_resolutionPresets) {
        m_presetCombo->addItem(tr(preset.label));
    }
    m_presetCombo->addItem(tr("自定义"));

    m_widthSpin = new QSpinBox(this);
    m_widthSpin->setObjectName(QStringLiteral("resolutionWidthSpin"));
    m_widthSpin->setRange(160, 7680);
    m_widthSpin->setSingleStep(2);
    m_widthSpin->setSuffix(tr(" px"));
    m_widthSpin->setToolTip(tr("自定义宽度（按偶数向下取整，4:2:0 格式要求）"));

    auto* times = new QLabel(QStringLiteral("×"), this);
    times->setObjectName(QStringLiteral("resolutionTimesLabel"));
    m_timesLabel = times;

    m_heightSpin = new QSpinBox(this);
    m_heightSpin->setObjectName(QStringLiteral("resolutionHeightSpin"));
    m_heightSpin->setRange(120, 4320);
    m_heightSpin->setSingleStep(2);
    m_heightSpin->setSuffix(tr(" px"));
    m_heightSpin->setToolTip(tr("自定义高度（按偶数向下取整，4:2:0 格式要求）"));

    row->addWidget(m_presetCombo, 1);
    row->addWidget(m_widthSpin);
    row->addWidget(times);
    row->addWidget(m_heightSpin);

    connect(m_presetCombo, &QComboBox::currentIndexChanged, this,
            &HydrocapResolutionRow::onPresetChanged);
    connect(m_widthSpin, &QSpinBox::valueChanged, this, &HydrocapResolutionRow::onCustomEdited);
    connect(m_heightSpin, &QSpinBox::valueChanged, this, &HydrocapResolutionRow::onCustomEdited);

    setResolution(g_defaultResolutionWidth, g_defaultResolutionHeight);
}

void HydrocapResolutionRow::setResolution(int width, int height)
{
    m_updating = true;
    m_presetCombo->setCurrentIndex(0);
    m_widthSpin->setValue(g_resolutionPresets[1].width);
    m_heightSpin->setValue(g_resolutionPresets[1].height);

    if (width <= 0 || height <= 0) {
        m_presetCombo->setCurrentIndex(0);
        m_widthSpin->setEnabled(false);
        m_heightSpin->setEnabled(false);
        m_widthSpin->setVisible(false);
        m_heightSpin->setVisible(false);
        m_timesLabel->setVisible(false);
        m_updating = false;
        return;
    }

    int matched = -1;
    for (int i = 1; i < static_cast<int>(g_resolutionPresets.size()); ++i) {
        if (g_resolutionPresets[static_cast<std::size_t>(i)].width == width
            && g_resolutionPresets[static_cast<std::size_t>(i)].height == height) {
            matched = i;
            break;
        }
    }
    if (matched >= 0) {
        m_presetCombo->setCurrentIndex(matched);
        m_widthSpin->setEnabled(false);
        m_heightSpin->setEnabled(false);
        m_widthSpin->setVisible(false);
        m_heightSpin->setVisible(false);
        m_timesLabel->setVisible(false);
    } else {
        m_widthSpin->setValue(width);
        m_heightSpin->setValue(height);
        m_presetCombo->setCurrentIndex(kCustomIndex);
        m_widthSpin->setEnabled(true);
        m_heightSpin->setEnabled(true);
        m_widthSpin->setVisible(true);
        m_heightSpin->setVisible(true);
        m_timesLabel->setVisible(true);
    }
    m_updating = false;
}

int HydrocapResolutionRow::resolutionWidth() const
{
    const int index = m_presetCombo->currentIndex();
    if (index == 0) {
        return 0;
    }
    if (index == kCustomIndex) {
        // 编码器要偶数：向下取偶，与 CLI --res 的规则一致。
        return m_widthSpin->value() & ~1;
    }
    return g_resolutionPresets[static_cast<std::size_t>(index)].width;
}

int HydrocapResolutionRow::resolutionHeight() const
{
    const int index = m_presetCombo->currentIndex();
    if (index == 0) {
        return 0;
    }
    if (index == kCustomIndex) {
        return m_heightSpin->value() & ~1;
    }
    return g_resolutionPresets[static_cast<std::size_t>(index)].height;
}

void HydrocapResolutionRow::onPresetChanged(int index)
{
    if (m_updating) {
        return;
    }
    const bool custom = index == kCustomIndex;
    m_widthSpin->setEnabled(custom);
    m_heightSpin->setEnabled(custom);
    // 预设/原始只要一个下拉；数字框只在"自定义"时出现，别让简洁模式多出两个灰框。
    m_widthSpin->setVisible(custom);
    m_heightSpin->setVisible(custom);
    m_timesLabel->setVisible(custom);
    if (index >= 0 && index < static_cast<int>(g_resolutionPresets.size())) {
        const QSignalBlocker blockWidth(m_widthSpin);
        const QSignalBlocker blockHeight(m_heightSpin);
        if (index > 0) {
            m_widthSpin->setValue(g_resolutionPresets[static_cast<std::size_t>(index)].width);
            m_heightSpin->setValue(g_resolutionPresets[static_cast<std::size_t>(index)].height);
        }
    }
    emit changed();
}

void HydrocapResolutionRow::onCustomEdited()
{
    if (m_updating) {
        return;
    }
    const QSignalBlocker block(m_presetCombo);
    m_presetCombo->setCurrentIndex(kCustomIndex);
    emit changed();
}

} // namespace hydrocap::gui
