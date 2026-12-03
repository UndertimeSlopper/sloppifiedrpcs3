#pragma once

#include "sl_components.h"

#ifdef HAVE_NVIDIA_STREAMLINE

#include <sl.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <vulkan/vulkan.h>
#include <sl_helpers_vk.h>

#include <memory>
#include <string>

namespace nvidia_sl
{
	// Entry points of sl.interposer.dll, resolved with GetProcAddress (no import library, DESIGN.md D6).
	struct core_api
	{
		PFun_slInit* init = nullptr;
		PFun_slShutdown* shutdown = nullptr;
		PFun_slIsFeatureSupported* is_feature_supported = nullptr;
		PFun_slIsFeatureLoaded* is_feature_loaded = nullptr;
		PFun_slSetFeatureLoaded* set_feature_loaded = nullptr;
		PFun_slGetFeatureRequirements* get_feature_requirements = nullptr;
		PFun_slGetFeatureVersion* get_feature_version = nullptr;
		PFun_slGetFeatureFunction* get_feature_function = nullptr;
		PFun_slGetNewFrameToken* get_new_frame_token = nullptr;
		PFun_slSetConstants* set_constants = nullptr;
		PFun_slSetTagForFrame* set_tag_for_frame = nullptr;
		PFun_slEvaluateFeature* evaluate_feature = nullptr;
		PFun_slAllocateResources* allocate_resources = nullptr;
		PFun_slFreeResources* free_resources = nullptr;
		PFun_slSetVulkanInfo* set_vulkan_info = nullptr;

		// Vulkan proxies exported by the interposer. Only the functions Streamline must intercept are taken
		// from these (DESIGN.md D6).
		PFN_vkGetInstanceProcAddr vk_get_instance_proc_addr = nullptr;
		PFN_vkGetDeviceProcAddr vk_get_device_proc_addr = nullptr;
	};

	struct load_options
	{
		bool frame_generation = false; // also load DLSS-G, Reflex and PCL (needs the frame generation files)
	};

	// Verified, loaded and initialized Streamline. One per process. Destruction calls slShutdown, unloads the
	// interposer and only then releases the locks on the verified files.
	class library
	{
	public:
		static std::unique_ptr<library> load(const load_options& options, std::string& error);
		~library();

		library(const library&) = delete;
		library& operator=(const library&) = delete;

		const core_api& api() const { return m_api; }
		bool frame_generation_loaded() const { return m_frame_generation; }

		// Feature function lookup; valid only after slSetVulkanInfo.
		template <typename T>
		T* feature_function(sl::Feature feature, const char* name) const
		{
			void* fn = nullptr;
			if (m_api.get_feature_function && m_api.get_feature_function(feature, name, fn) == sl::Result::eOk)
			{
				return reinterpret_cast<T*>(fn);
			}
			return nullptr;
		}

	private:
		library() = default;

		std::unique_ptr<verified_files> m_files;
		void* m_module = nullptr;
		core_api m_api{};
		bool m_initialized = false;
		bool m_frame_generation = false;
	};

	// Text for an sl::Result value, for logs.
	std::string_view result_name(sl::Result r);
}

#endif
