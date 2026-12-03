#include "stdafx.h"
#include "sl_probe.h"
#include "sl_components.h"
#include "sl_pins.h"

#include "Utilities/File.h"
#include "Utilities/StrUtil.h"

#include <charconv>
#include <mutex>

#ifdef HAVE_NVIDIA_STREAMLINE
#include "sl_loader.h"
#include <windows.h>
#endif

LOG_CHANNEL(sl_log, "NVIDIA");

namespace nvidia_sl
{
	namespace
	{
		constexpr std::string_view report_magic = "rpcs3-nvidia-probe 1";
		constexpr std::string_view cache_magic = "rpcs3-nvidia-capabilities 1";

		std::mutex g_cache_mutex;

		std::string format_adapters(std::string_view magic, const capabilities& caps)
		{
			std::string out(magic);
			fmt::append(out, "\nsdk\t%s\n", pins::sdk_version);

			if (!caps.error.empty())
			{
				fmt::append(out, "error\t%s\n", caps.error);
			}

			for (const auto& a : caps.adapters)
			{
				// Tab separated: names contain spaces, never tabs or newlines
				fmt::append(out, "adapter\t%s\t%x\t%x\t%u\t%u\t%u\t%u\t%u\t%s\t%s\n",
					a.name, a.vendor_id, a.device_id, a.driver_version,
					static_cast<u32>(a.super_resolution), static_cast<u32>(a.frame_generation),
					a.fg_max_multiplier, a.fg_max_measured ? 1u : 0u,
					a.sr_driver_required.empty() ? "-" : a.sr_driver_required,
					a.fg_driver_required.empty() ? "-" : a.fg_driver_required);
			}

			out += "end\n";
			return out;
		}

		bool parse_adapters(std::string_view magic, std::string_view text, capabilities& out)
		{
			out = {};
			bool has_magic = false, has_end = false, sdk_ok = false;

			for (std::string_view line : fmt::split_sv(text, {"\n", "\r"}))
			{
				// Anything printed before the report (a DLL writing to stdout) is skipped
				if (!has_magic)
				{
					has_magic = line == magic;
					continue;
				}

				const auto f = fmt::split_sv(line, {"\t"}, false);
				if (f.empty()) continue;

				if (f[0] == "end")
				{
					has_end = true;
				}
				else if (f[0] == "sdk" && f.size() == 2)
				{
					sdk_ok = f[1] == pins::sdk_version;
				}
				else if (f[0] == "error" && f.size() >= 2)
				{
					out.error = std::string(f[1]);
				}
				else if (f[0] == "adapter" && f.size() == 11)
				{
					const auto num = [](std::string_view s, int base) -> u64
					{
						u64 v = 0;
						std::from_chars(s.data(), s.data() + s.size(), v, base);
						return v;
					};

					const auto sup = [&](std::string_view s)
					{
						const u64 v = num(s, 10);
						return v <= static_cast<u64>(support::failed) ? static_cast<support>(v) : support::failed;
					};

					adapter_caps a;
					a.name = std::string(f[1]);
					a.vendor_id = static_cast<u32>(num(f[2], 16));
					a.device_id = static_cast<u32>(num(f[3], 16));
					a.driver_version = static_cast<u32>(num(f[4], 10));
					a.super_resolution = sup(f[5]);
					a.frame_generation = sup(f[6]);
					a.fg_max_multiplier = static_cast<u32>(std::clamp<u64>(num(f[7], 10), 1, 6));
					a.fg_max_measured = f[8] == "1";
					a.sr_driver_required = f[9] == "-" ? "" : std::string(f[9]);
					a.fg_driver_required = f[10] == "-" ? "" : std::string(f[10]);
					out.adapters.push_back(std::move(a));
				}
			}

			return has_magic && has_end && sdk_ok;
		}

		std::string cache_path()
		{
			const std::string root = root_directory();
			return root.empty() ? root : root + "/capabilities.txt";
		}
	}

	u32 documented_fg_limit(u32 vendor_id, u32 device_id)
	{
		if (vendor_id != 0x10de)
		{
			return 1;
		}

		return device_id >= 0x2b00 ? 6 : 2;
	}

	bool parse_probe_report(std::string_view text, capabilities& out)
	{
		return parse_adapters(report_magic, text, out);
	}

	const adapter_caps* find_adapter(const capabilities& caps, std::string_view name)
	{
		for (const auto& a : caps.adapters)
		{
			if (a.name == name) return &a;
		}

		return nullptr;
	}

	bool load_capability_cache(capabilities& out)
	{
		const std::string path = cache_path();
		if (path.empty())
		{
			return false;
		}

		std::lock_guard lock(g_cache_mutex);
		fs::file f(path);
		return f && parse_adapters(cache_magic, f.to_string(), out);
	}

	capabilities store_capability_cache(const capabilities& caps)
	{
		capabilities merged = caps;

		const std::string path = cache_path();
		if (path.empty() || !caps.error.empty())
		{
			return merged;
		}

		std::lock_guard lock(g_cache_mutex);

		// Keep limits the renderer measured for adapters whose driver did not change
		capabilities old;
		if (fs::file f(path); f && parse_adapters(cache_magic, f.to_string(), old))
		{
			for (auto& a : merged.adapters)
			{
				const adapter_caps* prev = find_adapter(old, a.name);
				if (prev && prev->fg_max_measured && prev->driver_version == a.driver_version && a.frame_generation == support::supported)
				{
					a.fg_max_multiplier = prev->fg_max_multiplier;
					a.fg_max_measured = true;
				}
			}
		}

		fs::write_file(path, fs::rewrite, format_adapters(cache_magic, merged));
		return merged;
	}

	void record_frame_generation_limit(std::string_view adapter_name, u32 driver_version, u32 max_multiplier)
	{
		const std::string path = cache_path();
		if (path.empty())
		{
			return;
		}

		std::lock_guard lock(g_cache_mutex);

		capabilities caps;
		fs::file f(path);
		if (!f || !parse_adapters(cache_magic, f.to_string(), caps))
		{
			return;
		}
		f.close();

		for (auto& a : caps.adapters)
		{
			if (a.name == adapter_name && a.driver_version == driver_version)
			{
				if (a.fg_max_measured && a.fg_max_multiplier == max_multiplier)
				{
					return;
				}

				a.fg_max_multiplier = std::clamp<u32>(max_multiplier, 1, 6);
				a.fg_max_measured = true;
				fs::write_file(path, fs::rewrite, format_adapters(cache_magic, caps));
				return;
			}
		}
	}

#ifndef HAVE_NVIDIA_STREAMLINE

	int run_probe_process()
	{
		return 1;
	}

#else

	namespace
	{
		support to_support(sl::Result r)
		{
			switch (r)
			{
			case sl::Result::eOk: return support::supported;
			case sl::Result::eErrorDriverOutOfDate: return support::driver_out_of_date;
			case sl::Result::eErrorOSOutOfDate: return support::os_out_of_date;
			case sl::Result::eErrorOSDisabledHWS: return support::hws_disabled;
			case sl::Result::eErrorAdapterNotSupported:
			case sl::Result::eErrorNoSupportedAdapterFound: return support::adapter_not_supported;
			case sl::Result::eErrorFeatureMissing:
			case sl::Result::eErrorNoPlugins: return support::not_installed;
			default: return support::failed;
			}
		}

		void write_stdout(const std::string& text)
		{
			const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
			if (out && out != INVALID_HANDLE_VALUE)
			{
				DWORD written = 0;
				WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
				FlushFileBuffers(out);
			}
		}

		std::string driver_required(const library& lib, sl::Feature feature)
		{
			sl::FeatureRequirements req{};
			if (lib.api().get_feature_requirements(feature, req) == sl::Result::eOk && req.driverVersionRequired)
			{
				return req.driverVersionRequired.toStr();
			}
			return {};
		}

		void probe(capabilities& caps)
		{
			// slInit before any Vulkan call
			std::string error;
			const auto lib = library::load({ .frame_generation = true }, error);
			if (!lib)
			{
				caps.error = error;
				return;
			}

			// The system loader directly; nothing here goes through Streamline's proxies
			const HMODULE vk = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			const auto gipa = vk ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void*>(GetProcAddress(vk, "vkGetInstanceProcAddr"))) : nullptr;
			const auto create_instance = gipa ? reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance")) : nullptr;

			if (!create_instance)
			{
				caps.error = "Vulkan is not available.";
				return;
			}

			VkApplicationInfo app{};
			app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
			app.pApplicationName = "RPCS3 NVIDIA probe";
			app.apiVersion = VK_API_VERSION_1_1;

			VkInstanceCreateInfo ici{};
			ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
			ici.pApplicationInfo = &app;

			VkInstance instance = VK_NULL_HANDLE;
			if (create_instance(&ici, nullptr, &instance) != VK_SUCCESS)
			{
				caps.error = "vkCreateInstance failed.";
				return;
			}

			const auto destroy_instance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
			const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
			const auto get_props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(instance, "vkGetPhysicalDeviceProperties2"));

			u32 count = 0;
			std::vector<VkPhysicalDevice> devices;
			if (enumerate && get_props2 && enumerate(instance, &count, nullptr) == VK_SUCCESS)
			{
				devices.resize(count);
				enumerate(instance, &count, devices.data());
				devices.resize(count);
			}

			const std::string sr_required = driver_required(*lib, sl::kFeatureDLSS);
			const std::string fg_required = lib->frame_generation_loaded() ? driver_required(*lib, sl::kFeatureDLSS_G) : std::string();

			for (VkPhysicalDevice pd : devices)
			{
				VkPhysicalDeviceIDProperties id{};
				id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
				VkPhysicalDeviceProperties2 props{};
				props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
				props.pNext = &id;
				get_props2(pd, &props);

				adapter_caps a;
				a.name = props.properties.deviceName;
				a.vendor_id = props.properties.vendorID;
				a.device_id = props.properties.deviceID;
				a.driver_version = props.properties.driverVersion;
				a.sr_driver_required = sr_required;
				a.fg_driver_required = fg_required;

				if (a.vendor_id != 0x10de)
				{
					a.super_resolution = support::adapter_not_supported;
					a.frame_generation = support::adapter_not_supported;
					caps.adapters.push_back(std::move(a));
					continue;
				}

				// Streamline's Vulkan path goes by the physical device and ignores the LUID when one is given;
				// the LUID is passed as well for builds that look at it first
				sl::AdapterInfo info{};
				info.vkPhysicalDevice = pd;
				if (id.deviceLUIDValid)
				{
					info.deviceLUID = id.deviceLUID;
					info.deviceLUIDSizeInBytes = VK_LUID_SIZE;
				}

				a.super_resolution = to_support(lib->api().is_feature_supported(sl::kFeatureDLSS, info));
				a.frame_generation = lib->frame_generation_loaded() ? to_support(lib->api().is_feature_supported(sl::kFeatureDLSS_G, info)) : support::not_installed;
				a.fg_max_multiplier = a.frame_generation == support::supported ? documented_fg_limit(a.vendor_id, a.device_id) : 1;

				caps.adapters.push_back(std::move(a));
			}

			destroy_instance(instance, nullptr);
			// vulkan-1.dll stays loaded until the process exits
		}
	}

	int run_probe_process()
	{
		// A crash in the driver or in NVIDIA's DLLs ends this process quietly; the parent sees no report
		SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
		SetUnhandledExceptionFilter([](EXCEPTION_POINTERS*) -> LONG
		{
			TerminateProcess(GetCurrentProcess(), 3);
			return EXCEPTION_EXECUTE_HANDLER;
		});

		capabilities caps;
		probe(caps);
		write_stdout(format_adapters(report_magic, caps));
		return caps.error.empty() ? 0 : 2;
	}

#endif
}
