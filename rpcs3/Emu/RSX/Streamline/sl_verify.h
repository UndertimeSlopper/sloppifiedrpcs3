#pragma once

#include "sl_components.h"

#include <span>
#include <string>
#include <string_view>

namespace nvidia_sl::verify
{
	std::string sha256_hex(std::span<const u8> data);

#ifdef HAVE_NVIDIA_STREAMLINE
	// A file opened for reading that nobody can write, rename or delete while it is open.
	class locked_file
	{
	public:
		locked_file() = default;
		explicit locked_file(std::wstring path);
		~locked_file();

		locked_file(const locked_file&) = delete;
		locked_file& operator=(const locked_file&) = delete;
		locked_file(locked_file&& other) noexcept;
		locked_file& operator=(locked_file&& other) noexcept;

		bool is_open() const { return m_handle != nullptr; }
		void* handle() const { return m_handle; }
		const std::wstring& path() const { return m_path; }
		u32 open_error() const { return m_error; }

	private:
		void close();

		void* m_handle = nullptr;
		std::wstring m_path;
		u32 m_error = 0;
	};

	bool sha256_file(const locked_file& file, std::string& hex, std::string& error);

	// WinVerifyTrust with the OS strong-signing policy and no revocation check (DESIGN.md D12). The primary
	// signer's certificate must name "NVIDIA Corporation" as common name.
	bool check_nvidia_authenticode(const locked_file& file, std::string& error);

	// Streamline's own check (sl_security.h): a valid primary signature plus a secondary signature made with
	// NVIDIA's Streamline key. Applies to sl.*.dll only.
	bool check_streamline_signature(const locked_file& file, std::string& error);

	// Hash against expected_sha256 (and the compile-time pin when it has one), then the signature checks.
	bool verify_file(const locked_file& file, std::string_view name, std::string_view expected_sha256, std::string& error);
#endif
}
