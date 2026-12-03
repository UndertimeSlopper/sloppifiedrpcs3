#pragma once

#include "util/types.hpp"

#include <string>
#include <string_view>
#include <vector>

// Capability probe (DESIGN.md D14, D24). Streamline and the driver are queried in a child process,
// "rpcs3 --nvidia-probe", so a crash or hang there cannot take down the UI. The result is cached and refined
// by the renderer with the frame generation limit it reads at run time.
namespace nvidia_sl
{
	enum class support : u8
	{
		supported,
		driver_out_of_date,
		os_out_of_date,
		hws_disabled,          // hardware-accelerated GPU scheduling is off
		adapter_not_supported, // GPU generation or vendor not supported for this feature
		not_installed,         // the feature's files are not installed
		failed,                // any other error
	};

	struct adapter_caps
	{
		std::string name;              // Vulkan device name, as in the adapter list
		u32 vendor_id = 0;
		u32 device_id = 0;
		u32 driver_version = 0;        // VkPhysicalDeviceProperties::driverVersion
		support super_resolution = support::failed;
		support frame_generation = support::failed;
		u32 fg_max_multiplier = 1;     // 1: no frame generation, otherwise 2 to 6
		bool fg_max_measured = false;  // set by the renderer from DLSSGState::numFramesToGenerateMax
		std::string sr_driver_required;
		std::string fg_driver_required;
	};

	struct capabilities
	{
		std::vector<adapter_caps> adapters;
		std::string error;
	};

	inline constexpr const char* probe_argument = "nvidia-probe";

	// Child process side: queries every Vulkan adapter, writes the report to stdout, returns the exit code.
	int run_probe_process();

	bool parse_probe_report(std::string_view text, capabilities& out);

	// Cache in the components folder. Removed with the components; replaced after each probe.
	// Storing keeps the frame generation limits the renderer measured and returns what was stored.
	bool load_capability_cache(capabilities& out);
	capabilities store_capability_cache(const capabilities& caps);

	// Called by the renderer once DLSS-G reports its real limit for the adapter in use.
	void record_frame_generation_limit(std::string_view adapter_name, u32 driver_version, u32 max_multiplier);

	const adapter_caps* find_adapter(const capabilities& caps, std::string_view name);

	// Multiplier limit NVIDIA documents for a GPU generation, used until the renderer has measured it:
	// GeForce RTX 50 series and newer (Blackwell, PCI device id 0x2B00 and up) generate up to 5 frames (6x),
	// RTX 40 series 1 frame (2x).
	u32 documented_fg_limit(u32 vendor_id, u32 device_id);
}
