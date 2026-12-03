#pragma once

#include "Emu/RSX/Streamline/sl_probe.h"

#include <QString>

#include <functional>

class QCheckBox;
class QComboBox;
class QGroupBox;
class QLabel;
class QPushButton;
class QWidget;

// The "NVIDIA DLSS" group on the GPU tab. Plain struct without Q_OBJECT (DESIGN.md D15).
// Super Resolution itself is selected through the Output Scaling combo box; this group holds the
// DLSS-specific options and shows why they are unavailable when they are.
struct nvidia_dlss_settings
{
	QGroupBox* group = nullptr;
	QLabel* status = nullptr;
	QPushButton* download = nullptr;
	QPushButton* remove = nullptr;

	QWidget* sr_options = nullptr;
	QComboBox* preset = nullptr;

	QWidget* fg_options = nullptr;
	QComboBox* frame_generation = nullptr;

	QWidget* input_options = nullptr;
	QComboBox* motion_vectors = nullptr;
	QComboBox* depth_source = nullptr;
	QCheckBox* depth_inverted = nullptr;

	explicit nvidia_dlss_settings(QWidget* parent);

	// State of the downloaded components, filled asynchronously by refresh_components().
	enum class components_state
	{
		checking,
		unsupported,
		not_installed,
		installed,
		invalid,
	};

	components_state components = components_state::checking;
	QString components_detail;
	bool components_frame_generation = false;

	// What the GPUs support, from the cache first and then from "rpcs3 --nvidia-probe" (DESIGN.md D24).
	enum class probe_state
	{
		idle,
		running,
		done,
		failed,
	};

	probe_state probe = probe_state::idle;
	nvidia_sl::capabilities capabilities;
	bool capabilities_valid = false;
	QString probe_error;

	// Called whenever the component or capability state changes; the owner recomputes the context and calls update().
	std::function<void()> on_changed;

	// Verifies the installed components on a worker thread, then calls on_changed.
	// Starts the capability probe when the components are installed and no probe ran in this session.
	void refresh_components();

	// Runs the capability probe in a child process.
	void start_probe();

	struct context
	{
		bool is_vulkan = false;
		bool dlss_selected = false;    // Output Scaling Mode is DLSS
		QString adapter;               // Selected Vulkan adapter name, empty for the default
	};

	struct state
	{
		bool sr_available = false;
		bool fg_available = false;
		int fg_max_multiplier = 1;     // 1 means no frame generation, 2..6 otherwise
		QString reason;                // Why Super Resolution is unavailable
		QString fg_reason;             // Why frame generation (or higher multipliers) is unavailable
	};

	// Computes availability for the given context and updates the widgets.
	state update(const context& ctx);

	// Platform support compiled into this build.
	static bool is_supported_build();

	// Greys out one entry of a combo box (used for the DLSS entry under Output Scaling).
	static void set_combo_item_enabled(QComboBox* box, int index, bool enabled, const QString& tooltip);
};
