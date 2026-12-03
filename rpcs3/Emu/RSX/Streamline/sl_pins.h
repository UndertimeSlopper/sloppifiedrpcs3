#pragma once

#include <array>
#include <string_view>

// Pinned Streamline release. Update with scripts/nvidia/pin_streamline.py; see DESIGN.md section 6.
namespace nvidia_sl::pins
{
	inline constexpr std::string_view sdk_version = "2.14.16";
	inline constexpr std::string_view archive_url = "https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip";
	inline constexpr std::string_view archive_sha256 = "32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b";

	// Upper bound for the download (the archive is about 263 MiB). Stops a misbehaving server early.
	inline constexpr unsigned long long archive_max_size = 400ull << 20;

	// Upper bound for a single extracted file.
	inline constexpr unsigned long long file_max_size = 256ull << 20;

	enum class file_group
	{
		core,             // required
		super_resolution, // required
		frame_generation, // optional as a whole: installed only if every file of the group verifies
	};

	struct file_pin
	{
		std::string_view name;   // file name in bin/x64/ of the archive and in the install folder
		file_group group;
		std::string_view sha256; // empty: taken from the verified archive at install time (DESIGN.md D11)
	};

	// Production binaries from bin/x64/ (not bin/x64/development/).
	// BEGIN FILE PINS (maintained by scripts/nvidia/pin_streamline.py)
	inline constexpr std::array<file_pin, 9> files =
	{{
		{ "sl.interposer.dll", file_group::core, "" },
		{ "sl.common.dll", file_group::core, "" },
		{ "sl.dlss.dll", file_group::super_resolution, "" },
		{ "nvngx_dlss.dll", file_group::super_resolution, "" },
		{ "sl.dlss_g.dll", file_group::frame_generation, "" },
		{ "nvngx_dlssg.dll", file_group::frame_generation, "" },
		{ "sl.reflex.dll", file_group::frame_generation, "" },
		{ "sl.pcl.dll", file_group::frame_generation, "" },
		{ "NvLowLatencyVk.dll", file_group::frame_generation, "" },
	}};
	// END FILE PINS

	// License files that the archive may carry for the installed binaries. When present they are compared with the
	// licenses accepted before the download; unknown texts are shown and must be accepted before installing.
	inline constexpr std::array<std::string_view, 3> archive_license_files =
	{
		"license.txt",            // archive root: Streamline license
		"nvngx_dlss.license.txt", // bin/x64/
		"reflex.license.txt",     // bin/x64/
	};
}
