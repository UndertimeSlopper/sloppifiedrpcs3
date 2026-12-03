#pragma once

#include "util/types.hpp"

#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// NVIDIA Streamline components: the pinned release, license acceptance, verification of the download,
// installation, and verification before every load. See DESIGN.md (D9 to D13).
//
// Only x64 Windows builds with Vulkan can use Streamline. Everything else compiles this API to stubs that
// report install_state::unsupported.

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__)) && !defined(_M_ARM64EC) && defined(HAVE_VULKAN)
#define HAVE_NVIDIA_STREAMLINE 1
#endif

namespace nvidia_sl
{
	struct license_text
	{
		std::string title;
		std::string text;   // exact bytes as published
		std::string sha256; // lowercase hex
	};

	// Licenses that must be accepted before the download starts.
	std::vector<license_text> required_licenses();

	bool is_license_accepted();
	bool record_license_acceptance(std::string& error);

	// %LOCALAPPDATA%\RPCS3\nvidia in UTF-8; empty where unsupported.
	std::string root_directory();

	std::string_view sdk_version();
	std::string_view archive_url();
	u64 archive_max_size();

	enum class install_state
	{
		unsupported,   // not an x64 Windows build
		not_installed,
		installed,     // all files present and verified
		invalid,       // present but failed verification; detail says why
	};

	struct status
	{
		install_state state = install_state::unsupported;
		std::string detail;
		std::string directory;
		bool frame_generation = false; // the optional frame generation files are installed and verified
	};

	// Full check: hashes and signatures of every file. Takes about a second.
	status query_status();

	// Extracted and verified files waiting in a staging folder.
	struct staged_install
	{
		std::string staging_dir;
		std::string manifest;
		std::vector<license_text> unknown_licenses; // must be shown and accepted before commit_install
		~staged_install();
	};

	struct prepare_result
	{
		std::unique_ptr<staged_install> staged;
		std::string error;
	};

	// Checks the downloaded archive against the pinned size bound and SHA-256, extracts the pinned files into a
	// staging folder and verifies each one (pinned SHA-256 where available, Authenticode signer, Streamline
	// signature). Nothing outside the staging folder is touched. Safe to call from a worker thread.
	prepare_result prepare_install(std::span<const u8> archive, const std::atomic<bool>* cancel = nullptr);

	// Moves a staged install into place, replacing an existing one. The staging folder is gone afterwards.
	bool commit_install(std::unique_ptr<staged_install> staged, std::string& error);

	// Removes everything under the components folder, including the license acceptance record.
	bool uninstall(std::string& error);

	// Load-time verification. Every file stays open without write or delete sharing until the object is
	// destroyed, so nothing can replace a file between the check and its use (DESIGN.md D13).
	class verified_files
	{
	public:
		virtual ~verified_files() = default;
		virtual const std::wstring& directory() const = 0;
		virtual std::wstring path(std::string_view name) const = 0;
		virtual bool has_frame_generation() const = 0;
	};

	std::unique_ptr<verified_files> open_verified(std::string& error);
}
