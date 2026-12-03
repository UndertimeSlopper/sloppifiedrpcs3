#include "stdafx.h"
#include "nvidia_dlss_settings.h"
#include "nvidia_components_dialog.h"

#include "Emu/RSX/Streamline/sl_components.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QtConcurrent>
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

	QObject::connect(download, &QPushButton::clicked, group, [this]()
	{
		if (nvidia_components::download_and_install(group))
		{
			refresh_components();
		}
	});

	QObject::connect(remove, &QPushButton::clicked, group, [this]()
	{
		if (nvidia_components::remove(group))
		{
			refresh_components();
		}
	});

	group->setVisible(is_supported_build());
}

bool nvidia_dlss_settings::is_supported_build()
{
#ifdef HAVE_NVIDIA_STREAMLINE
	return true;
#else
	return false;
#endif
}

void nvidia_dlss_settings::refresh_components()
{
	if (!is_supported_build())
	{
		components = components_state::unsupported;
		if (on_changed) on_changed();
		return;
	}

	components = components_state::checking;
	if (on_changed) on_changed();

	// The watcher belongs to the group box, so a closed dialog simply drops the result
	auto* watcher = new QFutureWatcher<nvidia_sl::status>(group);
	QObject::connect(watcher, &QFutureWatcher<nvidia_sl::status>::finished, group, [this, watcher]()
	{
		const nvidia_sl::status st = watcher->result();
		watcher->deleteLater();

		switch (st.state)
		{
		case nvidia_sl::install_state::unsupported: components = components_state::unsupported; break;
		case nvidia_sl::install_state::not_installed: components = components_state::not_installed; break;
		case nvidia_sl::install_state::installed: components = components_state::installed; break;
		case nvidia_sl::install_state::invalid: components = components_state::invalid; break;
		}

		components_detail = QString::fromStdString(st.detail);
		components_frame_generation = st.frame_generation;

		if (on_changed) on_changed();
	});

	watcher->setFuture(QtConcurrent::run([]() { return nvidia_sl::query_status(); }));
}

nvidia_dlss_settings::state nvidia_dlss_settings::update(const context& ctx)
{
	state st{};

	bool can_download = false;
	bool can_remove = false;

	switch (components)
	{
	case components_state::checking:
		st.reason = QObject::tr("Checking NVIDIA components...");
		break;
	case components_state::unsupported:
		st.reason = QObject::tr("NVIDIA DLSS is only available in the x64 Windows build.");
		break;
	case components_state::not_installed:
		st.reason = QObject::tr("NVIDIA components are not installed. They are downloaded from NVIDIA after you accept NVIDIA's license.");
		can_download = true;
		can_remove = nvidia_sl::is_license_accepted();
		break;
	case components_state::invalid:
		st.reason = QObject::tr("NVIDIA components failed verification and will not be loaded: %0\nDownload them again or remove them.").arg(components_detail);
		can_download = true;
		can_remove = true;
		break;
	case components_state::installed:
		can_download = true; // reinstall
		can_remove = true;
		st.sr_available = true;
		st.fg_available = components_frame_generation;
		st.fg_max_multiplier = components_frame_generation ? 6 : 1;
		if (!components_frame_generation)
		{
			st.fg_reason = QObject::tr("The frame generation components are not installed.");
		}
		break;
	}

	if (components == components_state::installed && !ctx.is_vulkan)
	{
		st.sr_available = false;
		st.fg_available = false;
		st.reason = QObject::tr("NVIDIA DLSS requires the Vulkan renderer.");
		st.fg_reason.clear();
	}

	download->setVisible(can_download);
	download->setText(components == components_state::installed ? QObject::tr("Download again...") : QObject::tr("Download NVIDIA components..."));
	remove->setVisible(can_remove);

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
