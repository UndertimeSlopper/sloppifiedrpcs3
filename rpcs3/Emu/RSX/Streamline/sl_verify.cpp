#include "stdafx.h"
#include "sl_verify.h"
#include "sl_pins.h"

#include "Crypto/sha256.h"
#include "Utilities/StrUtil.h"

#ifdef HAVE_NVIDIA_STREAMLINE
#include <windows.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

// Streamline's reference signature check. It defines non-inline functions and statics, so it is included in
// this translation unit only.
#include "sl_security.h"

#ifdef _MSC_VER
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")
#endif
#endif

namespace nvidia_sl::verify
{
	std::string sha256_hex(std::span<const u8> data)
	{
		u8 digest[32];
		mbedtls_sha256_context ctx;
		mbedtls_sha256_init(&ctx);
		mbedtls_sha256_starts_ret(&ctx, 0);

		for (usz pos = 0; pos < data.size();)
		{
			const usz n = std::min<usz>(data.size() - pos, 1u << 30);
			mbedtls_sha256_update_ret(&ctx, data.data() + pos, n);
			pos += n;
		}

		mbedtls_sha256_finish_ret(&ctx, digest);
		mbedtls_sha256_free(&ctx);

		std::string hex;
		hex.reserve(64);
		for (u8 b : digest)
		{
			fmt::append(hex, "%02x", b);
		}
		return hex;
	}

#ifdef HAVE_NVIDIA_STREAMLINE
	locked_file::locked_file(std::wstring path)
		: m_path(std::move(path))
	{
		// FILE_SHARE_READ only: others may read (and map for execution) but not write, rename or delete
		const HANDLE h = CreateFileW(m_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);

		if (h == INVALID_HANDLE_VALUE)
		{
			m_error = GetLastError();
			return;
		}

		// Refuse reparse points and anything that is not a plain file
		BY_HANDLE_FILE_INFORMATION info{};
		if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
			(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
		{
			m_error = ERROR_INVALID_DATA;
			CloseHandle(h);
			return;
		}

		m_handle = h;
	}

	locked_file::~locked_file()
	{
		close();
	}

	locked_file::locked_file(locked_file&& other) noexcept
		: m_handle(std::exchange(other.m_handle, nullptr))
		, m_path(std::move(other.m_path))
		, m_error(other.m_error)
	{
	}

	locked_file& locked_file::operator=(locked_file&& other) noexcept
	{
		if (this != &other)
		{
			close();
			m_handle = std::exchange(other.m_handle, nullptr);
			m_path = std::move(other.m_path);
			m_error = other.m_error;
		}
		return *this;
	}

	void locked_file::close()
	{
		if (m_handle)
		{
			CloseHandle(static_cast<HANDLE>(m_handle));
			m_handle = nullptr;
		}
	}

	bool sha256_file(const locked_file& file, std::string& hex, std::string& error)
	{
		const HANDLE h = static_cast<HANDLE>(file.handle());

		LARGE_INTEGER zero{};
		if (!h || !SetFilePointerEx(h, zero, nullptr, FILE_BEGIN))
		{
			error = "cannot read file";
			return false;
		}

		mbedtls_sha256_context ctx;
		mbedtls_sha256_init(&ctx);
		mbedtls_sha256_starts_ret(&ctx, 0);

		std::vector<u8> buf(1u << 20);
		u64 total = 0;

		while (true)
		{
			DWORD read = 0;
			if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr))
			{
				mbedtls_sha256_free(&ctx);
				error = fmt::format("read error %u", GetLastError());
				return false;
			}

			if (read == 0)
			{
				break;
			}

			mbedtls_sha256_update_ret(&ctx, buf.data(), read);
			total += read;

			if (total > pins::file_max_size)
			{
				mbedtls_sha256_free(&ctx);
				error = "file is too large";
				return false;
			}
		}

		u8 digest[32];
		mbedtls_sha256_finish_ret(&ctx, digest);
		mbedtls_sha256_free(&ctx);

		hex.clear();
		for (u8 b : digest)
		{
			fmt::append(hex, "%02x", b);
		}

		SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
		return true;
	}

	bool check_nvidia_authenticode(const locked_file& file, std::string& error)
	{
		WINTRUST_FILE_INFO file_info{};
		file_info.cbStruct = sizeof(file_info);
		file_info.pcwszFilePath = file.path().c_str();
		file_info.hFile = static_cast<HANDLE>(file.handle());

		CERT_STRONG_SIGN_PARA strong{};
		strong.cbSize = sizeof(strong);
		strong.dwInfoChoice = CERT_STRONG_SIGN_OID_INFO_CHOICE;
		strong.pszOID = const_cast<LPSTR>(szOID_CERT_STRONG_SIGN_OS_CURRENT);

		WINTRUST_SIGNATURE_SETTINGS sig_settings{};
		sig_settings.cbStruct = sizeof(sig_settings);
		sig_settings.dwFlags = WSS_VERIFY_SPECIFIC;
		sig_settings.dwIndex = 0;
		sig_settings.pCryptoPolicy = &strong;

		WINTRUST_DATA data{};
		data.cbStruct = sizeof(data);
		data.dwUIChoice = WTD_UI_NONE;
		data.fdwRevocationChecks = WTD_REVOKE_NONE;
		data.dwUnionChoice = WTD_CHOICE_FILE;
		data.pFile = &file_info;
		data.dwStateAction = WTD_STATEACTION_VERIFY;
		data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
		data.pSignatureSettings = &sig_settings;

		GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
		const LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);

		bool ok = false;

		if (status != ERROR_SUCCESS)
		{
			error = fmt::format("Authenticode signature is not valid (0x%08x)", static_cast<u32>(status));
		}
		else if (CRYPT_PROVIDER_DATA* prov = WTHelperProvDataFromStateData(data.hWVTStateData))
		{
			CRYPT_PROVIDER_SGNR* signer = WTHelperGetProvSignerFromChain(prov, 0, FALSE, 0);
			CRYPT_PROVIDER_CERT* cert = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;

			if (cert && cert->pCert)
			{
				wchar_t name[256]{};
				CertGetNameStringW(cert->pCert, CERT_NAME_ATTR_TYPE, 0, const_cast<char*>(szOID_COMMON_NAME), name, static_cast<DWORD>(std::size(name)));

				ok = std::wstring_view(name) == L"NVIDIA Corporation";

				if (!ok)
				{
					error = fmt::format("signed by \"%s\", not NVIDIA Corporation", wchar_to_utf8(name));
				}
			}
			else
			{
				error = "signer certificate not found";
			}
		}
		else
		{
			error = "signature data not available";
		}

		data.dwStateAction = WTD_STATEACTION_CLOSE;
		WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);

		return ok;
	}

	bool check_streamline_signature(const locked_file& file, std::string& error)
	{
		if (!sl::security::verifyEmbeddedSignature(file.path().c_str()))
		{
			error = "Streamline signature check failed";
			return false;
		}

		return true;
	}

	bool verify_file(const locked_file& file, std::string_view name, std::string_view expected_sha256, std::string& error)
	{
		if (!file.is_open())
		{
			error = fmt::format("%s: cannot open (error %u)", name, file.open_error());
			return false;
		}

		std::string hex;
		if (!sha256_file(file, hex, error))
		{
			error = fmt::format("%s: %s", name, error);
			return false;
		}

		for (const auto& pin : pins::files)
		{
			if (pin.name == name && !pin.sha256.empty() && pin.sha256 != hex)
			{
				error = fmt::format("%s: SHA-256 does not match the pinned value", name);
				return false;
			}
		}

		if (expected_sha256 != hex)
		{
			error = fmt::format("%s: SHA-256 does not match the manifest", name);
			return false;
		}

		std::string sig_error;
		if (!check_nvidia_authenticode(file, sig_error))
		{
			error = fmt::format("%s: %s", name, sig_error);
			return false;
		}

		if (name.starts_with("sl.") && !check_streamline_signature(file, sig_error))
		{
			error = fmt::format("%s: %s", name, sig_error);
			return false;
		}

		return true;
	}
#endif
}
