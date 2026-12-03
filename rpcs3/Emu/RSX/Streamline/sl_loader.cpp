#include "stdafx.h"
#include "sl_loader.h"

#ifdef HAVE_NVIDIA_STREAMLINE

#include "sl_pins.h"
#include "Utilities/StrUtil.h"
#include "rpcs3_version.h"

#include <windows.h>

LOG_CHANNEL(sl_log, "NVIDIA");

namespace nvidia_sl
{
	namespace
	{
		// Identifies this application to Streamline and NGX (engine eCustom needs a project id)
		constexpr const char* project_id = "4f6a8c1e-3b5d-4e7a-9c2f-8d1b6e0a5c37";

		std::atomic<bool> g_loaded{false};

		void log_callback(sl::LogType type, const char* msg)
		{
			std::string_view text = msg ? msg : "";
			while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
			{
				text.remove_suffix(1);
			}

			switch (type)
			{
			case sl::LogType::eError: sl_log.error("Streamline: %s", text); break;
			case sl::LogType::eWarn: sl_log.warning("Streamline: %s", text); break;
			default: sl_log.notice("Streamline: %s", text); break;
			}
		}

		template <typename T>
		bool resolve(HMODULE module, const char* name, T*& out)
		{
			out = reinterpret_cast<T*>(reinterpret_cast<void*>(GetProcAddress(module, name)));
			return out != nullptr;
		}
	}

	std::unique_ptr<library> library::load(const load_options& options, std::string& error)
	{
		if (g_loaded.exchange(true))
		{
			error = "Streamline is already loaded in this process.";
			return nullptr;
		}

		std::unique_ptr<library> lib(new library());

		const auto fail = [&](std::string msg) -> std::unique_ptr<library>
		{
			error = std::move(msg);
			sl_log.error("%s", error);
			lib.reset(); // runs slShutdown/FreeLibrary as needed
			return nullptr;
		};

		// Hashes, signatures and folder contents are checked here, and the files stay locked from now on
		lib->m_files = open_verified(error);
		if (!lib->m_files)
		{
			return fail(error);
		}

		const std::wstring interposer = lib->m_files->path("sl.interposer.dll");

		// Full path plus altered search path: dependencies resolve from the verified folder first
		HMODULE module = LoadLibraryExW(interposer.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!module)
		{
			return fail(fmt::format("Could not load sl.interposer.dll (error %u)", GetLastError()));
		}

		lib->m_module = module;
		core_api& api = lib->m_api;

		const bool ok =
			resolve(module, "slInit", api.init) &&
			resolve(module, "slShutdown", api.shutdown) &&
			resolve(module, "slIsFeatureSupported", api.is_feature_supported) &&
			resolve(module, "slIsFeatureLoaded", api.is_feature_loaded) &&
			resolve(module, "slSetFeatureLoaded", api.set_feature_loaded) &&
			resolve(module, "slGetFeatureRequirements", api.get_feature_requirements) &&
			resolve(module, "slGetFeatureVersion", api.get_feature_version) &&
			resolve(module, "slGetFeatureFunction", api.get_feature_function) &&
			resolve(module, "slGetNewFrameToken", api.get_new_frame_token) &&
			resolve(module, "slSetConstants", api.set_constants) &&
			resolve(module, "slSetTagForFrame", api.set_tag_for_frame) &&
			resolve(module, "slEvaluateFeature", api.evaluate_feature) &&
			resolve(module, "slAllocateResources", api.allocate_resources) &&
			resolve(module, "slFreeResources", api.free_resources) &&
			resolve(module, "slSetVulkanInfo", api.set_vulkan_info);

		api.vk_get_instance_proc_addr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void*>(GetProcAddress(module, "vkGetInstanceProcAddr")));
		api.vk_get_device_proc_addr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(reinterpret_cast<void*>(GetProcAddress(module, "vkGetDeviceProcAddr")));

		if (!ok || !api.vk_get_instance_proc_addr || !api.vk_get_device_proc_addr)
		{
			return fail("sl.interposer.dll does not export the expected functions.");
		}

		lib->m_frame_generation = options.frame_generation && lib->m_files->has_frame_generation();

		std::vector<sl::Feature> features{ sl::kFeatureDLSS };
		if (lib->m_frame_generation)
		{
			features.push_back(sl::kFeatureDLSS_G);
			features.push_back(sl::kFeatureReflex);
			features.push_back(sl::kFeaturePCL);
		}

		const std::wstring plugin_dir = lib->m_files->directory();
		const wchar_t* plugin_paths[] = { plugin_dir.c_str() };
		const std::string engine_version = rpcs3::get_verbose_version();

		sl::Preferences pref{};
		pref.showConsole = false;
		pref.logLevel = sl::LogLevel::eDefault;
		pref.pathsToPlugins = plugin_paths;
		pref.numPathsToPlugins = 1;
		pref.pathToLogsAndData = nullptr;
		pref.logMessageCallback = log_callback;
		// No OTA updates and no downloaded plugins: only the verified, pinned files are loaded (DESIGN.md D7)
		pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
		pref.featuresToLoad = features.data();
		pref.numFeaturesToLoad = static_cast<u32>(features.size());
		pref.applicationId = 0;
		pref.engine = sl::EngineType::eCustom;
		pref.engineVersion = engine_version.c_str();
		pref.projectId = project_id;
		pref.renderAPI = sl::RenderAPI::eVulkan;

		const sl::Result res = api.init(pref, sl::kSDKVersion);
		if (res != sl::Result::eOk)
		{
			return fail(fmt::format("slInit failed: %s", result_name(res)));
		}

		lib->m_initialized = true;
		sl_log.notice("Streamline %s initialized (frame generation %s)", pins::sdk_version, lib->m_frame_generation ? "loaded" : "not loaded");
		return lib;
	}

	library::~library()
	{
		if (m_initialized && m_api.shutdown)
		{
			const sl::Result res = m_api.shutdown();
			if (res != sl::Result::eOk)
			{
				sl_log.error("slShutdown failed: %s", result_name(res));
			}
		}

		if (m_module)
		{
			FreeLibrary(static_cast<HMODULE>(m_module));
		}

		// Plugins and NGX DLLs may only be unlocked once nothing can load them any more
		m_files.reset();
		g_loaded = false;
	}

	std::string_view result_name(sl::Result r)
	{
		switch (r)
		{
		case sl::Result::eOk: return "eOk";
		case sl::Result::eErrorIO: return "eErrorIO";
		case sl::Result::eErrorDriverOutOfDate: return "eErrorDriverOutOfDate";
		case sl::Result::eErrorOSOutOfDate: return "eErrorOSOutOfDate";
		case sl::Result::eErrorOSDisabledHWS: return "eErrorOSDisabledHWS";
		case sl::Result::eErrorDeviceNotCreated: return "eErrorDeviceNotCreated";
		case sl::Result::eErrorNoSupportedAdapterFound: return "eErrorNoSupportedAdapterFound";
		case sl::Result::eErrorAdapterNotSupported: return "eErrorAdapterNotSupported";
		case sl::Result::eErrorNoPlugins: return "eErrorNoPlugins";
		case sl::Result::eErrorVulkanAPI: return "eErrorVulkanAPI";
		case sl::Result::eErrorNGXFailed: return "eErrorNGXFailed";
		case sl::Result::eErrorMissingInputParameter: return "eErrorMissingInputParameter";
		case sl::Result::eErrorNotInitialized: return "eErrorNotInitialized";
		case sl::Result::eErrorInitNotCalled: return "eErrorInitNotCalled";
		case sl::Result::eErrorInvalidParameter: return "eErrorInvalidParameter";
		case sl::Result::eErrorMissingConstants: return "eErrorMissingConstants";
		case sl::Result::eErrorFeatureMissing: return "eErrorFeatureMissing";
		case sl::Result::eErrorFeatureNotSupported: return "eErrorFeatureNotSupported";
		case sl::Result::eErrorFeatureMissingHooks: return "eErrorFeatureMissingHooks";
		case sl::Result::eErrorFeatureFailedToLoad: return "eErrorFeatureFailedToLoad";
		case sl::Result::eErrorFeatureMissingDependency: return "eErrorFeatureMissingDependency";
		case sl::Result::eErrorInvalidState: return "eErrorInvalidState";
		case sl::Result::eWarnOutOfVRAM: return "eWarnOutOfVRAM";
		default: return "error";
		}
	}
}

#endif
