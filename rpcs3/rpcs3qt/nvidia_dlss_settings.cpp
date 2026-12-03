#include "stdafx.h"
#include "nvidia_dlss_settings.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QStandardItemModel>
#include <QVBoxLayout>

namespace
{
	QWidget* make_row_container(QWidget* parent, QFormLayout*& form)
	{
		QWidget* w = new QWidget(parent);
		form = new QFormLayout(w);
		form->setContentsMargins(0, 0, 0, 0);
		form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		return w;
	}

	void set_item_enabled(QComboBox* box, int index, bool enabled, const QString& tooltip)
	{
		auto* model = qobject_cast<QStandardItemModel*>(box ? box->model() : nullptr);
		if (!model || index < 0 || index >= model->rowCount())
		{
			return;
		}

		QStandardItem* item = model->item(index);
		item->setEnabled(enabled);
		item->setToolTip(enabled ? QString() : tooltip);
	}

	int item_value(const QComboBox* box, int index)
	{
		const QVariantList list = box->itemData(index).toList();
		return list.size() == 2 ? list[1].toInt() : -1;
	}
}

nvidia_dlss_settings::nvidia_dlss_settings(QWidget* parent)
{
	group = new QGroupBox(QObject::tr("NVIDIA DLSS"), parent);
	group->setObjectName("gb_nvidia_dlss");

	QVBoxLayout* layout = new QVBoxLayout(group);

	status = new QLabel(group);
	status->setWordWrap(true);
	status->setTextFormat(Qt::PlainText);
	layout->addWidget(status);

	QHBoxLayout* buttons = new QHBoxLayout();
	download = new QPushButton(QObject::tr("Download NVIDIA components..."), group);
	remove = new QPushButton(QObject::tr("Remove"), group);
	buttons->addWidget(download, 1);
	buttons->addWidget(remove);
	layout->addLayout(buttons);

	QFormLayout* form = nullptr;

	sr_options = make_row_container(group, form);
	preset = new QComboBox(sr_options);
	form->addRow(QObject::tr("Preset"), preset);
	layout->addWidget(sr_options);

	fg_options = make_row_container(group, form);
	frame_generation = new QComboBox(fg_options);
	form->addRow(QObject::tr("Frame Generation"), frame_generation);
	layout->addWidget(fg_options);

	input_options = make_row_container(group, form);
	motion_vectors = new QComboBox(input_options);
	depth_source = new QComboBox(input_options);
	depth_inverted = new QCheckBox(QObject::tr("Depth inverted"), input_options);
	form->addRow(QObject::tr("Motion vectors"), motion_vectors);
	form->addRow(QObject::tr("Depth"), depth_source);
	form->addRow(depth_inverted);
	layout->addWidget(input_options);

	// Filled in by the components manager once it exists in this build.
	download->setVisible(false);
	remove->setVisible(false);

	group->setVisible(is_supported_build());
}

bool nvidia_dlss_settings::is_supported_build()
{
#ifdef _WIN32
	return true;
#else
	return false;
#endif
}

nvidia_dlss_settings::state nvidia_dlss_settings::update(const context& ctx)
{
	state st{};

	if (!is_supported_build())
	{
		st.reason = QObject::tr("NVIDIA DLSS is only available in the Windows build.");
	}
	else if (!ctx.is_vulkan)
	{
		st.reason = QObject::tr("NVIDIA DLSS requires the Vulkan renderer.");
	}
	else
	{
		st.reason = QObject::tr("NVIDIA components are not installed.");
	}

	if (!st.fg_available && st.fg_reason.isEmpty())
	{
		st.fg_reason = st.reason;
	}

	const bool any_available = st.sr_available || st.fg_available;

	status->setText(any_available ? (st.fg_available ? QString() : st.fg_reason) : st.reason);
	status->setVisible(!status->text().isEmpty());

	sr_options->setEnabled(st.sr_available && ctx.dlss_selected);
	sr_options->setToolTip(st.sr_available ? (ctx.dlss_selected ? QString() : QObject::tr("Select NVIDIA DLSS Super Resolution under Output Scaling to use a preset.")) : st.reason);

	fg_options->setEnabled(st.fg_available);
	fg_options->setToolTip(st.fg_available ? QString() : st.fg_reason);

	// Multipliers above what the GPU supports stay visible but cannot be picked.
	for (int i = 0; i < frame_generation->count(); i++)
	{
		const int multiplier = item_value(frame_generation, i) + 1; // 0 = Off, 1 = 2x, ...
		const bool allowed = multiplier == 1 || (st.fg_available && multiplier <= st.fg_max_multiplier);
		set_item_enabled(frame_generation, i, allowed, st.fg_available ? QObject::tr("Not supported by this GPU.") : st.fg_reason);
	}

	input_options->setEnabled(any_available && (ctx.dlss_selected || st.fg_available));

	return st;
}

void nvidia_dlss_settings::set_combo_item_enabled(QComboBox* box, int index, bool enabled, const QString& tooltip)
{
	set_item_enabled(box, index, enabled, tooltip);
}
