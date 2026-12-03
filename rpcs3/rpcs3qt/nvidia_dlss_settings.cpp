#include "stdafx.h"
#include "nvidia_dlss_settings.h"
#include "nvidia_components_dialog.h"

#include "Emu/RSX/Streamline/sl_components.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QtConcurrent>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QProcess>
#include <QPushButton>
#include <QStandardItemModel>
#include <QTimer>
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

	// The probe runs once per session (and again after each install); later dialogs use the cache.
	bool s_probed_this_session = false;

	// Generous: the first run makes the driver build its NGX caches
	constexpr int probe_timeout_ms = 30'000;

	struct components_result
	{
		nvidia_sl::status status;
		nvidia_sl::capabilities cached;
		bool cached_valid = false;
	};

	enum class feature
	{
		super_resolution,
		frame_generation,
	};

	QString unsupported_reason(feature f, const nvidia_sl::adapter_caps& a)
	{
		const bool sr = f == feature::super_resolution;
		const nvidia_sl::support s = sr ? a.super_resolution : a.frame_generation;
		const std::string& required = sr ? a.sr_driver_required : a.fg_driver_required;
		const QString name = sr ? QObject::tr("DLSS Super Resolution") : QObject::tr("DLSS Frame Generation");

		switch (s)
		{
		case nvidia_sl::support::supported:
			return {};
		case nvidia_sl::support::driver_out_of_date:
			return required.empty()
				? QObject::tr("%0 needs a newer NVIDIA driver.").arg(name)
				: QObject::tr("%0 needs NVIDIA driver %1 or newer.").arg(name).arg(QString::fromStdString(required));
		case nvidia_sl::support::os_out_of_date:
			return QObject::tr("%0 needs a newer version of Windows.").arg(name);
		case nvidia_sl::support::hws_disabled:
			return QObject::tr("%0 needs hardware-accelerated GPU scheduling. Turn it on in the Windows graphics settings and restart the PC.").arg(name);
		case nvidia_sl::support::adapter_not_supported:
			if (a.vendor_id != 0x10de)
			{
				return QObject::tr("%0 needs an NVIDIA GeForce RTX GPU.").arg(name);
			}
			return sr
				? QObject::tr("This GPU does not support DLSS Super Resolution. It needs a GeForce RTX GPU.")
				: QObject::tr("This GPU does not support DLSS Frame Generation. It needs a GeForce RTX 40 series GPU or newer.");
		case nvidia_sl::support::not_installed:
			return sr
				? QObject::tr("The NVIDIA components are incomplete. Download them again.")
				: QObject::tr("The frame generation components are not installed.");
		case nvidia_sl::support::failed:
			break;
		}

		return QObject::tr("%0 is not available on this GPU. See the log for details.").arg(name);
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
	auto* watcher = new QFutureWatcher<components_result>(group);
	QObject::connect(watcher, &QFutureWatcher<components_result>::finished, group, [this, watcher]()
	{
		const components_result res = watcher->result();
		watcher->deleteLater();

		switch (res.status.state)
		{
		case nvidia_sl::install_state::unsupported: components = components_state::unsupported; break;
		case nvidia_sl::install_state::not_installed: components = components_state::not_installed; break;
		case nvidia_sl::install_state::installed: components = components_state::installed; break;
		case nvidia_sl::install_state::invalid: components = components_state::invalid; break;
		}

		components_detail = QString::fromStdString(res.status.detail);
		components_frame_generation = res.status.frame_generation;

		if (components != components_state::installed)
		{
			// The next install is probed afresh
			s_probed_this_session = false;
		}

		if (probe != probe_state::running)
		{
			capabilities = res.cached;
			capabilities_valid = res.cached_valid;
			probe = probe_state::idle;
			probe_error.clear();
		}

		if (components == components_state::installed && probe == probe_state::idle && (!s_probed_this_session || !capabilities_valid))
		{
			start_probe();
		}

		if (on_changed) on_changed();
	});

	watcher->setFuture(QtConcurrent::run([]()
	{
		components_result res;
		res.status = nvidia_sl::query_status();

		if (res.status.state == nvidia_sl::install_state::installed)
		{
			res.cached_valid = nvidia_sl::load_capability_cache(res.cached);
		}

		return res;
	}));
}

void nvidia_dlss_settings::start_probe()
{
	probe = probe_state::running;
	probe_error.clear();

	QProcess* proc = new QProcess(group);
	proc->setProcessChannelMode(QProcess::SeparateChannels);
	proc->setStandardErrorFile(QProcess::nullDevice());

	const auto finish = [this, proc](const QString& error)
	{
		if (probe != probe_state::running)
		{
			return;
		}

		const QByteArray out = proc->readAllStandardOutput();
		proc->deleteLater();

		nvidia_sl::capabilities result;
		const bool parsed = error.isEmpty() && nvidia_sl::parse_probe_report(std::string_view(out.constData(), out.size()), result);

		if (components != components_state::installed)
		{
			// Removed while the check ran
			probe = probe_state::idle;
		}
		else if (parsed && result.error.empty())
		{
			capabilities = nvidia_sl::store_capability_cache(result);
			capabilities_valid = true;
			probe = probe_state::done;
			s_probed_this_session = true;
		}
		else
		{
			probe = probe_state::failed;
			probe_error = !error.isEmpty() ? error
				: !result.error.empty() ? QString::fromStdString(result.error)
				: QObject::tr("The check ended without a result (exit code %0).").arg(proc->exitCode());
		}

		if (on_changed) on_changed();
	};

	QObject::connect(proc, &QProcess::finished, group, [proc, finish](int, QProcess::ExitStatus status)
	{
		finish(status == QProcess::NormalExit ? QString() : QObject::tr("The check stopped unexpectedly (exit code 0x%0).").arg(static_cast<uint>(proc->exitCode()), 0, 16));
	});

	QObject::connect(proc, &QProcess::errorOccurred, group, [finish](QProcess::ProcessError err)
	{
		// Crashed and Timedout also emit finished; FailedToStart does not
		if (err == QProcess::FailedToStart)
		{
			finish(QObject::tr("The check could not be started."));
		}
	});

	QTimer::singleShot(probe_timeout_ms, proc, [proc, finish]()
	{
		finish(QObject::tr("The check did not finish in time."));
		proc->kill();
	});

	proc->start(QCoreApplication::applicationFilePath(), { QStringLiteral("--%0").arg(QString::fromLatin1(nvidia_sl::probe_argument)) });

	if (on_changed) on_changed();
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
		break;
	}

	if (components == components_state::installed)
	{
		const nvidia_sl::adapter_caps* adapter = capabilities_valid ? nvidia_sl::find_adapter(capabilities, ctx.adapter.toStdString()) : nullptr;

		if (!ctx.is_vulkan)
		{
			st.reason = QObject::tr("NVIDIA DLSS requires the Vulkan renderer.");
		}
		else if (ctx.adapter.isEmpty())
		{
			st.reason = QObject::tr("No Vulkan GPU was found.");
		}
		else if (!adapter)
		{
			switch (probe)
			{
			case probe_state::idle:
			case probe_state::running:
				st.reason = QObject::tr("Checking what this GPU supports...");
				break;
			case probe_state::failed:
				st.reason = QObject::tr("Could not check what this GPU supports: %0").arg(probe_error);
				break;
			case probe_state::done:
				st.reason = QObject::tr("The NVIDIA check did not report this GPU.");
				break;
			}
		}
		else
		{
			st.sr_available = adapter->super_resolution == nvidia_sl::support::supported;
			st.reason = unsupported_reason(feature::super_resolution, *adapter);

			if (!components_frame_generation)
			{
				st.fg_reason = QObject::tr("The frame generation components are not installed.");
			}
			else
			{
				st.fg_available = adapter->frame_generation == nvidia_sl::support::supported && adapter->fg_max_multiplier >= 2;
				st.fg_max_multiplier = st.fg_available ? static_cast<int>(adapter->fg_max_multiplier) : 1;
				st.fg_reason = unsupported_reason(feature::frame_generation, *adapter);
			}
		}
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
	fg_options->setToolTip(st.fg_available
		? QObject::tr("Generates frames between the emulated ones. VSync is ignored while it is on: DLSS Frame Generation does not support VSync with Vulkan. Use G-SYNC or the driver's VSync setting instead.")
		: st.fg_reason);

	// Multipliers above what the GPU supports stay visible but cannot be picked.
	for (int i = 0; i < frame_generation->count(); i++)
	{
		const int multiplier = item_value(frame_generation, i) + 1; // 0 = Off, 1 = 2x, ...
		const bool allowed = multiplier == 1 || (st.fg_available && multiplier <= st.fg_max_multiplier);
		set_item_enabled(frame_generation, i, allowed, st.fg_available ? QObject::tr("Multi Frame Generation needs a GeForce RTX 50 series GPU or newer.") : st.fg_reason);
	}

	input_options->setEnabled(any_available && (ctx.dlss_selected || st.fg_available));

	return st;
}

void nvidia_dlss_settings::set_combo_item_enabled(QComboBox* box, int index, bool enabled, const QString& tooltip)
{
	set_item_enabled(box, index, enabled, tooltip);
}
