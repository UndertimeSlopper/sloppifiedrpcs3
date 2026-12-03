#include "stdafx.h"
#include "sl_components.h"
#include "sl_pins.h"
#include "sl_verify.h"
#include "sl_zip.h"

#include "Utilities/File.h"
#include "Utilities/StrUtil.h"

#include <algorithm>
#include <map>
#include <set>

#ifdef HAVE_NVIDIA_STREAMLINE
#include <windows.h>
#include <shlobj.h>

#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#endif
#endif

LOG_CHANNEL(sl_log, "NVIDIA");

namespace nvidia_sl
{
	namespace
	{
#include "sl_license_texts.inc"

		constexpr std::string_view manifest_magic = "rpcs3-nvidia-streamline 1";
		constexpr std::string_view acceptance_magic = "rpcs3-nvidia-license-acceptance 1";
	}

	std::vector<license_text> required_licenses()
	{
		return
		{
			{ std::string(license_rtx_sdks_title), std::string(license_rtx_sdks_text, sizeof(license_rtx_sdks_text) - 1), std::string(license_rtx_sdks_sha256) },
			{ std::string(license_streamline_title), std::string(license_streamline_text, sizeof(license_streamline_text) - 1), std::string(license_streamline_sha256) },
		};
	}

	std::string_view sdk_version()
	{
		return pins::sdk_version;
	}

	std::string_view archive_url()
	{
		return pins::archive_url;
	}

	u64 archive_max_size()
	{
		return pins::archive_max_size;
	}

	staged_install::~staged_install()
	{
		if (!staging_dir.empty())
		{
			fs::remove_all(staging_dir, true, true);
		}
	}

#ifndef HAVE_NVIDIA_STREAMLINE

	std::string root_directory() { return {}; }
	bool is_license_accepted() { return false; }
	bool record_license_acceptance(std::string& error) { error = "Not supported on this platform"; return false; }
	status query_status() { return { install_state::unsupported, "NVIDIA DLSS needs the x64 Windows build.", {}, false }; }
	prepare_result prepare_install(std::span<const u8>, const std::atomic<bool>*) { return { nullptr, "Not supported on this platform" }; }
	bool commit_install(std::unique_ptr<staged_install>, std::string& error) { error = "Not supported on this platform"; return false; }
	bool uninstall(std::string& error) { error = "Not supported on this platform"; return false; }
	std::unique_ptr<verified_files> open_verified(std::string& error) { error = "Not supported on this platform"; return nullptr; }

#else

	namespace
	{
		std::wstring root_dir()
		{
			std::wstring base;
			PWSTR known = nullptr;

			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &known)) && known)
			{
				base = known;
			}

			CoTaskMemFree(known);

			if (base.empty())
			{
				return {};
			}

			return base + L"\\RPCS3\\nvidia";
		}

		std::wstring install_dir()
		{
			const std::wstring root = root_dir();
			return root.empty() ? root : root + L"\\streamline-" + utf8_to_wchar(pins::sdk_version);
		}

		std::string to_utf8(const std::wstring& s)
		{
			return wchar_to_utf8(s);
		}

		bool ensure_dir(const std::wstring& path)
		{
			return fs::create_path(to_utf8(path));
		}

		bool write_new_file(const std::wstring& path, std::span<const u8> data, std::string& error)
		{
			const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (h == INVALID_HANDLE_VALUE)
			{
				error = fmt::format("cannot create %s (error %u)", to_utf8(path), GetLastError());
				return false;
			}

			bool ok = true;
			for (usz pos = 0; ok && pos < data.size();)
			{
				DWORD written = 0;
				const DWORD n = static_cast<DWORD>(std::min<usz>(data.size() - pos, 1u << 30));
				ok = WriteFile(h, data.data() + pos, n, &written, nullptr) && written == n;
				pos += written;
			}

			ok = ok && FlushFileBuffers(h);
			CloseHandle(h);

			if (!ok)
			{
				error = fmt::format("cannot write %s", to_utf8(path));
				DeleteFileW(path.c_str());
			}

			return ok;
		}

		bool read_small_file(const std::wstring& path, std::string& out)
		{
			verify::locked_file f(path);
			if (!f.is_open())
			{
				return false;
			}

			LARGE_INTEGER size{};
			if (!GetFileSizeEx(static_cast<HANDLE>(f.handle()), &size) || size.QuadPart > (1 << 20))
			{
				return false;
			}

			out.resize(static_cast<usz>(size.QuadPart));
			DWORD read = 0;
			return ReadFile(static_cast<HANDLE>(f.handle()), out.data(), static_cast<DWORD>(out.size()), &read, nullptr) && read == out.size();
		}

		std::string utc_timestamp()
		{
			SYSTEMTIME t{};
			GetSystemTime(&t);
			return fmt::format("%04u-%02u-%02uT%02u:%02u:%02uZ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		}

		std::string lower(std::string_view s)
		{
			std::string r(s);
			std::transform(r.begin(), r.end(), r.begin(), [](char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); });
			return r;
		}

		std::vector<std::string_view> split_words(std::string_view line)
		{
			std::vector<std::string_view> words;
			while (!line.empty())
			{
				const usz start = line.find_first_not_of(' ');
				if (start == umax) break;
				line.remove_prefix(start);
				const usz end = std::min(line.find(' '), line.size());
				words.push_back(line.substr(0, end));
				line.remove_prefix(end);
			}
			return words;
		}

		struct manifest
		{
			std::string version;
			std::string archive_sha256;
			std::map<std::string, std::string> files;    // pinned DLLs: name -> sha256
			std::map<std::string, std::string> licenses; // license texts from the archive: name -> sha256
		};

		bool parse_manifest(std::string_view text, manifest& m)
		{
			bool magic = false;

			for (std::string_view line : fmt::split_sv(text, {"\n", "\r"}))
			{
				const auto w = split_words(line);
				if (w.empty())
				{
					continue;
				}

				if (!magic)
				{
					if (line != manifest_magic) return false;
					magic = true;
				}
				else if (w[0] == "version" && w.size() == 2) m.version = w[1];
				else if (w[0] == "archive" && w.size() == 2) m.archive_sha256 = w[1];
				else if (w[0] == "file" && w.size() == 3) m.files.emplace(w[1], w[2]);
				else if (w[0] == "license" && w.size() == 3) m.licenses.emplace(w[1], w[2]);
				else return false;
			}

			return magic;
		}

		std::string format_manifest(const manifest& m)
		{
			std::string s(manifest_magic);
			fmt::append(s, "\nversion %s\narchive %s\n", m.version, m.archive_sha256);
			for (const auto& [name, hash] : m.files) fmt::append(s, "file %s %s\n", name, hash);
			for (const auto& [name, hash] : m.licenses) fmt::append(s, "license %s %s\n", name, hash);
			return s;
		}

		const pins::file_pin* find_pin(std::string_view name)
		{
			for (const auto& pin : pins::files)
			{
				if (pin.name == name) return &pin;
			}
			return nullptr;
		}

		class verified_files_impl final : public verified_files
		{
		public:
			std::wstring m_dir;
			std::vector<std::pair<std::string, verify::locked_file>> m_files;
			bool m_frame_generation = false;

			const std::wstring& directory() const override { return m_dir; }
			bool has_frame_generation() const override { return m_frame_generation; }

			std::wstring path(std::string_view name) const override
			{
				return m_dir + L"\\" + utf8_to_wchar(name);
			}
		};

		std::unique_ptr<verified_files_impl> verify_directory(const std::wstring& dir, std::string& error, manifest* out_manifest = nullptr)
		{
			if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES)
			{
				error.clear(); // not installed
				return nullptr;
			}

			std::string text;
			manifest m;
			if (!read_small_file(dir + L"\\manifest.txt", text) || !parse_manifest(text, m))
			{
				error = "The component manifest is missing or damaged.";
				return nullptr;
			}

			if (m.version != pins::sdk_version || m.archive_sha256 != pins::archive_sha256)
			{
				error = fmt::format("Installed components (Streamline %s) do not match the version this build expects (%s).", m.version, pins::sdk_version);
				return nullptr;
			}

			// The folder may contain only what the manifest lists (DESIGN.md D13)
			std::set<std::string> allowed{ "manifest.txt" };
			for (const auto& [name, hash] : m.files)
			{
				if (!find_pin(name))
				{
					error = fmt::format("The manifest lists an unexpected file: %s", name);
					return nullptr;
				}
				allowed.insert(lower(name));
			}
			for (const auto& [name, hash] : m.licenses) allowed.insert(lower(name));

			WIN32_FIND_DATAW fd{};
			const HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
			if (find == INVALID_HANDLE_VALUE)
			{
				error = "Cannot list the components folder.";
				return nullptr;
			}

			do
			{
				const std::wstring_view wname = fd.cFileName;
				if (wname == L"." || wname == L"..") continue;

				const std::string name = to_utf8(fd.cFileName);
				if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || !allowed.contains(lower(name)))
				{
					FindClose(find);
					error = fmt::format("Unexpected item in the components folder: %s", name);
					return nullptr;
				}
			}
			while (FindNextFileW(find, &fd));
			FindClose(find);

			auto result = std::make_unique<verified_files_impl>();
			result->m_dir = dir;

			usz fg_files = 0, fg_total = 0;

			for (const auto& pin : pins::files)
			{
				const bool optional = pin.group == pins::file_group::frame_generation;
				fg_total += optional;

				const auto it = m.files.find(std::string(pin.name));
				if (it == m.files.end())
				{
					if (!optional)
					{
						error = fmt::format("Required file missing: %s", pin.name);
						return nullptr;
					}
					continue;
				}

				verify::locked_file f(result->path(pin.name));
				if (!verify::verify_file(f, pin.name, it->second, error))
				{
					return nullptr;
				}

				fg_files += optional;
				result->m_files.emplace_back(std::string(pin.name), std::move(f));
			}

			result->m_frame_generation = fg_files == fg_total;

			if (fg_files != 0 && fg_files != fg_total)
			{
				error = "The frame generation files are incomplete.";
				return nullptr;
			}

			if (out_manifest)
			{
				*out_manifest = std::move(m);
			}

			return result;
		}

		// Matches "bin/x64/<name>" or "<one folder>/bin/x64/<name>" (or "<name>" at the root when root_level is set)
		bool archive_path_matches(std::string path, std::string_view name, bool root_level)
		{
			std::replace(path.begin(), path.end(), '\\', '/');
			path = lower(path);

			const std::string want = root_level ? lower(name) : "bin/x64/" + lower(name);

			if (path == want) return true;

			const usz slash = path.find('/');
			return slash != umax && slash > 0 && path.substr(slash + 1) == want;
		}
	}

	std::string root_directory()
	{
		return to_utf8(root_dir());
	}

	bool is_license_accepted()
	{
		const std::wstring root = root_dir();
		std::string text;

		if (root.empty() || !read_small_file(root + L"\\license-acceptance.txt", text))
		{
			return false;
		}

		std::set<std::string> accepted;
		bool magic = false;

		for (std::string_view line : fmt::split_sv(text, {"\n", "\r"}))
		{
			if (!magic)
			{
				magic = line == acceptance_magic;
				continue;
			}

			const auto w = split_words(line);
			if (w.size() >= 2 && w[0] == "sha256")
			{
				accepted.emplace(w[1]);
			}
		}

		for (const auto& lic : required_licenses())
		{
			if (!accepted.contains(lic.sha256))
			{
				return false;
			}
		}

		return magic;
	}

	bool record_license_acceptance(std::string& error)
	{
		const std::wstring root = root_dir();
		if (root.empty() || !ensure_dir(root))
		{
			error = "Cannot create the components folder.";
			return false;
		}

		std::string text(acceptance_magic);
		fmt::append(text, "\naccepted %s\n", utc_timestamp());
		for (const auto& lic : required_licenses())
		{
			fmt::append(text, "sha256 %s %s\n", lic.sha256, lic.title);
		}

		const std::wstring path = root + L"\\license-acceptance.txt";
		DeleteFileW(path.c_str());

		if (!write_new_file(path, { reinterpret_cast<const u8*>(text.data()), text.size() }, error))
		{
			return false;
		}

		sl_log.notice("NVIDIA license acceptance recorded");
		return true;
	}

	status query_status()
	{
		status st;
		st.directory = to_utf8(install_dir());

		std::string error;
		const auto files = verify_directory(install_dir(), error);

		if (files)
		{
			st.state = install_state::installed;
			st.frame_generation = files->has_frame_generation();
		}
		else if (error.empty())
		{
			st.state = install_state::not_installed;
		}
		else
		{
			st.state = install_state::invalid;
			st.detail = std::move(error);
		}

		return st;
	}

	prepare_result prepare_install(std::span<const u8> archive, const std::atomic<bool>* cancel)
	{
		prepare_result result;
		const auto cancelled = [&]() { return cancel && cancel->load(); };

		if (archive.size() > pins::archive_max_size)
		{
			result.error = "The download is larger than expected.";
			return result;
		}

		const std::string archive_hash = verify::sha256_hex(archive);
		if (archive_hash != pins::archive_sha256)
		{
			sl_log.error("Archive SHA-256 mismatch: got %s, expected %s", archive_hash, pins::archive_sha256);
			result.error = "The download does not match the pinned SHA-256 checksum. Nothing was installed.";
			return result;
		}

		std::vector<zip::entry> entries;
		if (!zip::read_directory(archive, entries, result.error))
		{
			return result;
		}

		const std::wstring root = root_dir();
		if (root.empty() || !ensure_dir(root))
		{
			result.error = "Cannot create the components folder.";
			return result;
		}

		auto staged = std::make_unique<staged_install>();
		const std::wstring staging = root + utf8_to_wchar(fmt::format("\\staging-%x-%x", GetCurrentProcessId(), GetTickCount64()));

		if (!CreateDirectoryW(staging.c_str(), nullptr))
		{
			result.error = "Cannot create a staging folder.";
			return result;
		}

		staged->staging_dir = to_utf8(staging);

		manifest m;
		m.version = pins::sdk_version;
		m.archive_sha256 = archive_hash;

		const auto find_entry = [&](std::string_view name, bool root_level, const zip::entry*& found) -> bool
		{
			found = nullptr;
			for (const auto& e : entries)
			{
				if (archive_path_matches(e.name, name, root_level))
				{
					if (found)
					{
						result.error = fmt::format("The archive contains %s more than once.", name);
						return false;
					}
					found = &e;
				}
			}
			return true;
		};

		// DLLs
		std::string fg_problem;
		std::vector<std::string> fg_written;

		for (const auto& pin : pins::files)
		{
			if (cancelled())
			{
				result.error = "Cancelled.";
				return result;
			}

			const bool optional = pin.group == pins::file_group::frame_generation;

			if (optional && !fg_problem.empty())
			{
				continue;
			}

			const zip::entry* e = nullptr;
			if (!find_entry(pin.name, false, e))
			{
				return result;
			}

			std::string error;
			std::vector<u8> data;

			if (!e)
			{
				error = fmt::format("%s is not in the archive", pin.name);
			}
			else if (zip::extract(archive, *e, data, pins::file_max_size, error))
			{
				const std::string hash = verify::sha256_hex(data);
				const std::wstring path = staging + L"\\" + utf8_to_wchar(pin.name);

				if (write_new_file(path, data, error))
				{
					verify::locked_file f(path);
					if (verify::verify_file(f, pin.name, hash, error))
					{
						m.files.emplace(std::string(pin.name), hash);
						if (optional) fg_written.emplace_back(pin.name);
						continue;
					}
				}
			}

			if (!optional)
			{
				result.error = std::move(error);
				return result;
			}

			fg_problem = std::move(error);
		}

		if (!fg_problem.empty())
		{
			// Frame generation is installed as a whole or not at all
			sl_log.warning("Frame generation components not installed: %s", fg_problem);

			for (const auto& name : fg_written)
			{
				DeleteFileW((staging + L"\\" + utf8_to_wchar(name)).c_str());
				m.files.erase(name);
			}
		}

		// License files shipped in the archive
		const auto known = required_licenses();

		for (const std::string_view name : pins::archive_license_files)
		{
			const zip::entry* e = nullptr;
			if (!find_entry(name, name == "license.txt", e))
			{
				return result;
			}

			if (!e)
			{
				continue;
			}

			std::vector<u8> data;
			if (!zip::extract(archive, *e, data, 1 << 20, result.error))
			{
				return result;
			}

			const std::string hash = verify::sha256_hex(data);

			if (!write_new_file(staging + L"\\" + utf8_to_wchar(name), data, result.error))
			{
				return result;
			}

			m.licenses.emplace(std::string(name), hash);

			if (std::none_of(known.begin(), known.end(), [&](const license_text& l) { return l.sha256 == hash; }))
			{
				staged->unknown_licenses.push_back({ std::string(name), std::string(data.begin(), data.end()), hash });
			}
		}

		staged->manifest = format_manifest(m);

		if (!write_new_file(staging + L"\\manifest.txt", { reinterpret_cast<const u8*>(staged->manifest.data()), staged->manifest.size() }, result.error))
		{
			return result;
		}

		// Final check of the staged folder exactly as it will be used
		std::string error;
		if (!verify_directory(staging, error))
		{
			result.error = error.empty() ? "Staged files failed verification." : error;
			return result;
		}

		result.staged = std::move(staged);
		return result;
	}

	bool commit_install(std::unique_ptr<staged_install> staged, std::string& error)
	{
		if (!staged || staged->staging_dir.empty())
		{
			error = "Nothing to install.";
			return false;
		}

		const std::wstring root = root_dir();
		const std::wstring target = install_dir();
		const std::wstring staging = utf8_to_wchar(staged->staging_dir);
		const std::wstring old = root + utf8_to_wchar(fmt::format("\\old-%x-%x", GetCurrentProcessId(), GetTickCount64()));

		const bool had_previous = GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES;

		if (had_previous && !MoveFileExW(target.c_str(), old.c_str(), 0))
		{
			error = "The installed components are in use. Stop the running game and try again.";
			return false;
		}

		if (!MoveFileExW(staging.c_str(), target.c_str(), 0))
		{
			error = fmt::format("Cannot move the components into place (error %u).", GetLastError());

			if (had_previous)
			{
				MoveFileExW(old.c_str(), target.c_str(), 0);
			}

			return false;
		}

		staged->staging_dir.clear();

		// Capabilities were probed against the previous files
		DeleteFileW((root + L"\\capabilities.txt").c_str());

		// Remove leftovers: the previous install, other versions, abandoned staging folders
		WIN32_FIND_DATAW fd{};
		const HANDLE find = FindFirstFileW((root + L"\\*").c_str(), &fd);
		if (find != INVALID_HANDLE_VALUE)
		{
			do
			{
				const std::wstring name = fd.cFileName;
				const std::wstring path = root + L"\\" + name;

				if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && path != target &&
					(name.starts_with(L"old-") || name.starts_with(L"staging-") || name.starts_with(L"streamline-")))
				{
					fs::remove_all(to_utf8(path), true, true);
				}
			}
			while (FindNextFileW(find, &fd));
			FindClose(find);
		}

		sl_log.notice("NVIDIA Streamline %s components installed to %s", pins::sdk_version, to_utf8(target));
		return true;
	}

	bool uninstall(std::string& error)
	{
		const std::wstring root = root_dir();
		if (root.empty())
		{
			error = "Cannot locate the components folder.";
			return false;
		}

		if (GetFileAttributesW(root.c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			return true;
		}

		// Move the folder away first so a partial delete cannot leave a half-working install behind
		const std::wstring trash = root + utf8_to_wchar(fmt::format(".delete-%x-%x", GetCurrentProcessId(), GetTickCount64()));
		if (!MoveFileExW(root.c_str(), trash.c_str(), 0))
		{
			error = "The components are in use. Stop the running game and try again.";
			return false;
		}

		if (!fs::remove_all(to_utf8(trash), true, true))
		{
			sl_log.warning("Could not delete all of %s", to_utf8(trash));
		}

		sl_log.notice("NVIDIA components removed");
		return true;
	}

	std::unique_ptr<verified_files> open_verified(std::string& error)
	{
		auto files = verify_directory(install_dir(), error);

		if (!files && error.empty())
		{
			error = "NVIDIA components are not installed.";
		}

		return files;
	}

#endif
}
