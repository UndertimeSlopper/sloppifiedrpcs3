#include "stdafx.h"
#include "vk_streamline.h"
#include "../vkutils/device.h"

#include "Emu/RSX/Streamline/sl_components.h"

#ifdef HAVE_NVIDIA_STREAMLINE
#include "Emu/RSX/Streamline/sl_loader.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#endif

LOG_CHANNEL(sl_log, "NVIDIA");

namespace vk
{
#ifndef HAVE_NVIDIA_STREAMLINE

	struct streamline_runtime::impl {};

	std::unique_ptr<streamline_runtime> streamline_runtime::create(const options&) { return nullptr; }
	streamline_runtime::streamline_runtime(std::unique_ptr<impl> m) : m(std::move(m)) {}
	streamline_runtime::~streamline_runtime() = default;
	void streamline_runtime::select_adapter(const physical_device&) {}
	bool streamline_runtime::super_resolution_active() const { return false; }
	bool streamline_runtime::frame_generation_active() const { return false; }
	const nvidia_sl::library* streamline_runtime::library() const { return nullptr; }
	sl::FrameToken* streamline_runtime::frame_token() { return nullptr; }
	void streamline_runtime::mark(frame_marker) {}
	void streamline_runtime::end_frame() {}
	void streamline_runtime::set_low_latency(bool) {}
	u64 streamline_runtime::frame_serial() const { return 0; }
	void streamline_runtime::extend_instance(VkInstanceCreateInfo&, std::vector<const char*>&) {}
	void streamline_runtime::extend_device(VkPhysicalDevice, VkDeviceCreateInfo&, std::vector<const char*>&, std::vector<VkDeviceQueueCreateInfo>&) {}
	void streamline_runtime::on_device_created(VkInstance, VkPhysicalDevice, VkDevice) {}
	void streamline_runtime::on_device_destroy(VkDevice) {}
	PFN_vkVoidFunction streamline_runtime::get_instance_proc(VkInstance, const char*) { return nullptr; }
	PFN_vkVoidFunction streamline_runtime::get_device_proc(VkDevice, const char*) { return nullptr; }

#else

	namespace
	{
		// VK_QUEUE_OPTICAL_FLOW_BIT_NV, spelled out so older Vulkan headers still build
		constexpr VkQueueFlags queue_optical_flow_bit = 0x00000100;

		// Entry points Streamline intercepts whenever it is active (DESIGN.md D6, D29): the manual hooking guide lists
		// all of them as mandatory, and its present hook runs the per-frame housekeeping. Nothing else goes through it.
		constexpr std::array<std::string_view, 2> hooked_instance_procs = { "vkCreateWin32SurfaceKHR", "vkDestroySurfaceKHR" };
		constexpr std::array<std::string_view, 6> hooked_device_procs =
		{
			"vkCreateSwapchainKHR", "vkDestroySwapchainKHR", "vkGetSwapchainImagesKHR",
			"vkAcquireNextImageKHR", "vkQueuePresentKHR", "vkDeviceWaitIdle",
		};

		// Feature structures promoted to Vulkan 1.3. None may be chained next to VkPhysicalDeviceVulkan13Features.
		constexpr std::array<VkStructureType, 13> promoted_13_feature_types =
		{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES,
		};

		struct requirements
		{
			std::vector<std::string> instance_extensions;
			std::vector<std::string> device_extensions;
			std::vector<std::string> features12;
			std::vector<std::string> features13;
			u32 compute_queues = 0;
			u32 graphics_queues = 0;
			u32 optical_flow_queues = 0;
		};

		std::vector<sl::Feature> feature_set(bool super_resolution, bool frame_generation)
		{
			std::vector<sl::Feature> features;
			if (super_resolution)
			{
				features.push_back(sl::kFeatureDLSS);
			}
			if (frame_generation)
			{
				features.push_back(sl::kFeatureDLSS_G);
				features.push_back(sl::kFeatureReflex);
				features.push_back(sl::kFeaturePCL);
			}
			return features;
		}

		std::string_view feature_name(sl::Feature f)
		{
			switch (f)
			{
			case sl::kFeatureDLSS: return "DLSS";
			case sl::kFeatureDLSS_G: return "DLSS-G";
			case sl::kFeatureReflex: return "Reflex";
			case sl::kFeaturePCL: return "PCL";
			default: return "feature";
			}
		}

		void add_unique(std::vector<std::string>& list, const char* const* names, u32 count)
		{
			for (u32 i = 0; names && i < count; i++)
			{
				if (names[i] && std::find(list.begin(), list.end(), names[i]) == list.end())
				{
					list.emplace_back(names[i]);
				}
			}
		}

		// Queue counts are summed: each feature asks for the queues it uses itself
		bool collect(const nvidia_sl::library& lib, std::span<const sl::Feature> features, requirements& out)
		{
			for (sl::Feature f : features)
			{
				sl::FeatureRequirements req{};
				if (const sl::Result r = lib.api().get_feature_requirements(f, req); r != sl::Result::eOk)
				{
					sl_log.error("slGetFeatureRequirements(%s) failed: %s", feature_name(f), nvidia_sl::result_name(r));
					return false;
				}

				add_unique(out.instance_extensions, req.vkInstanceExtensions, req.vkNumInstanceExtensions);
				add_unique(out.device_extensions, req.vkDeviceExtensions, req.vkNumDeviceExtensions);
				add_unique(out.features12, req.vkFeatures12, req.vkNumFeatures12);
				add_unique(out.features13, req.vkFeatures13, req.vkNumFeatures13);
				out.compute_queues += req.vkNumComputeQueuesRequired;
				out.graphics_queues += req.vkNumGraphicsQueuesRequired;
				out.optical_flow_queues += req.vkNumOpticalFlowQueuesRequired;
			}

			return true;
		}

		std::vector<const char*> c_strings(const std::vector<std::string>& list)
		{
			std::vector<const char*> out;
			for (const auto& s : list)
			{
				out.push_back(s.c_str());
			}
			return out;
		}

		// Every member after sType and pNext of the core feature structures is a VkBool32
		template <typename T>
		std::span<VkBool32> feature_bits(T& s)
		{
			constexpr usz offset = offsetof(T, pNext) + sizeof(void*);
			static_assert((sizeof(T) - offset) % sizeof(VkBool32) == 0);
			return { reinterpret_cast<VkBool32*>(reinterpret_cast<u8*>(&s) + offset), (sizeof(T) - offset) / sizeof(VkBool32) };
		}

		template <typename T>
		bool is_subset(T requested, T supported)
		{
			const auto req = feature_bits(requested);
			const auto sup = feature_bits(supported);
			for (usz i = 0; i < req.size(); i++)
			{
				if (req[i] && !sup[i]) return false;
			}
			return true;
		}

		template <typename T>
		void merge_into(T& dst, T src)
		{
			const auto d = feature_bits(dst);
			const auto s = feature_bits(src);
			for (usz i = 0; i < d.size(); i++)
			{
				d[i] = d[i] || s[i];
			}
		}

		VkBaseOutStructure* find_in_chain(const void* chain, VkStructureType type)
		{
			for (auto* p = static_cast<VkBaseOutStructure*>(const_cast<void*>(chain)); p; p = p->pNext)
			{
				if (p->sType == type) return p;
			}
			return nullptr;
		}

		struct queue_slot
		{
			u32 family = 0;
			u32 index = 0;
			u32 count = 0;
		};

		struct device_plan
		{
			requirements req;
			VkPhysicalDeviceVulkan12Features features12{};
			VkPhysicalDeviceVulkan13Features features13{};
			bool use_features13 = false;
			queue_slot graphics, compute, optical_flow;
			bool native_optical_flow = false;
		};
	}

	struct streamline_runtime::impl
	{
		enum class stage
		{
			loaded,         // slInit done
			instance_ready, // instance extended
			adapter_ready,  // the selected GPU supports at least one wanted feature
			device_extended,
			active,         // slSetVulkanInfo done
			off,
		};

		std::unique_ptr<nvidia_sl::library> lib;
		stage state = stage::loaded;
		bool want_super_resolution = false;
		bool want_frame_generation = false;
		bool super_resolution = false;
		bool frame_generation = false;

		bool api13 = false;
		VkApplicationInfo app{};
		std::vector<std::string> instance_extensions;
		std::vector<std::string> device_extensions;
		VkPhysicalDeviceVulkan12Features features12{};
		VkPhysicalDeviceVulkan13Features features13{};
		VkPhysicalDeviceFeatures core_features{};
		std::array<float, 64> priorities{};
		sl::VulkanInfo vk_info{};

		sl::FrameToken* frame = nullptr; // current frame, null between end_frame() and the next frame_token()
		u64 serial = 0;
		u32 markers_sent = 0;            // bit per frame_marker for the current frame

		// Reflex and PCL, with frame generation only
		PFun_slReflexSetOptions* reflex_set_options = nullptr;
		PFun_slReflexSleep* reflex_sleep = nullptr;
		PFun_slPCLSetMarker* pcl_set_marker = nullptr;
		bool low_latency = false;

		void send_marker(sl::PCLMarker marker)
		{
			if (pcl_set_marker && frame)
			{
				if (const sl::Result r = pcl_set_marker(marker, *frame); r != sl::Result::eOk)
				{
					sl_log.trace("slPCLSetMarker(%u) failed: %s", static_cast<u32>(marker), nvidia_sl::result_name(r));
				}
			}
		}

		void turn_off(std::string_view why)
		{
			if (state != stage::off)
			{
				sl_log.warning("NVIDIA Streamline is off for this session: %s", why);
			}

			state = stage::off;
			super_resolution = false;
			frame_generation = false;
			frame = nullptr;
			reflex_set_options = nullptr;
			reflex_sleep = nullptr;
			pcl_set_marker = nullptr;
			lib.reset(); // slShutdown; never called while Streamline's entry points are in use
		}

		bool plan(VkPhysicalDevice gpu, bool sr, bool fg, const VkDeviceCreateInfo& info, const std::vector<VkDeviceQueueCreateInfo>& queues, device_plan& out) const
		{
			const std::vector<sl::Feature> features = feature_set(sr, fg);
			if (!collect(*lib, features, out.req))
			{
				return false;
			}

			// Extensions
			u32 count = 0;
			vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr);
			std::vector<VkExtensionProperties> available(count);
			vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, available.data());
			available.resize(count);

			for (const auto& name : out.req.device_extensions)
			{
				if (std::none_of(available.begin(), available.end(), [&](const VkExtensionProperties& p) { return name == p.extensionName; }))
				{
					sl_log.notice("Device extension %s is not available", name);
					return false;
				}
			}

			// Features
			VkPhysicalDeviceProperties props{};
			vkGetPhysicalDeviceProperties(gpu, &props);
			const bool device13 = props.apiVersion >= VK_API_VERSION_1_3;

			VkPhysicalDeviceVulkan13Features supported13{};
			supported13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
			VkPhysicalDeviceVulkan12Features supported12{};
			supported12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
			supported12.pNext = device13 ? &supported13 : nullptr;
			VkPhysicalDeviceFeatures2 features2{};
			features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
			features2.pNext = &supported12;
			vkGetPhysicalDeviceFeatures2(gpu, &features2);

			// The motion vector pass writes RG16F storage images (DESIGN.md D27)
			if (!features2.features.shaderStorageImageExtendedFormats)
			{
				sl_log.notice("shaderStorageImageExtendedFormats is not supported");
				return false;
			}

			std::vector<const char*> names12 = c_strings(out.req.features12);
			out.features12 = sl::getVkPhysicalDeviceVulkan12Features(::size32(names12), names12.data());
			if (!is_subset(out.features12, supported12))
			{
				sl_log.notice("A Vulkan 1.2 feature Streamline needs is not supported");
				return false;
			}

			if (!out.req.features13.empty())
			{
				if (!api13 || !device13)
				{
					sl_log.notice("Streamline needs Vulkan 1.3 features, which this driver or loader cannot provide");
					return false;
				}

				std::vector<const char*> names13 = c_strings(out.req.features13);
				out.features13 = sl::getVkPhysicalDeviceVulkan13Features(::size32(names13), names13.data());
				if (!is_subset(out.features13, supported13))
				{
					sl_log.notice("A Vulkan 1.3 feature Streamline needs is not supported");
					return false;
				}

				// Only synchronization2 is moved into the 1.3 structure; any other promoted structure in the
				// renderer's chain would make the chain invalid.
				for (VkStructureType type : promoted_13_feature_types)
				{
					if (type != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES && find_in_chain(info.pNext, type))
					{
						sl_log.error("Device feature chain holds structure type %d, which cannot be combined with Vulkan 1.3 features", static_cast<int>(type));
						return false;
					}
				}

				out.use_features13 = true;
			}

			// Queues: added after the renderer's own queues in the same families
			u32 family_count = 0;
			vkGetPhysicalDeviceQueueFamilyProperties(gpu, &family_count, nullptr);
			std::vector<VkQueueFamilyProperties> families(family_count);
			vkGetPhysicalDeviceQueueFamilyProperties(gpu, &family_count, families.data());

			std::vector<u32> used(family_count, 0);
			for (const auto& q : queues)
			{
				if (q.queueFamilyIndex < family_count) used[q.queueFamilyIndex] += q.queueCount;
			}

			if (queues.empty() || queues[0].queueFamilyIndex >= family_count || !(families[queues[0].queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT))
			{
				sl_log.error("Unexpected device queue layout");
				return false;
			}

			const auto reserve = [&](u32 family, u32 n, queue_slot& slot)
			{
				slot = { family, used[family], n };
				if (used[family] + n > families[family].queueCount || used[family] + n > priorities.size())
				{
					return false;
				}
				used[family] += n;
				return true;
			};

			const u32 graphics_family = queues[0].queueFamilyIndex;
			if (!reserve(graphics_family, out.req.graphics_queues, out.graphics))
			{
				sl_log.notice("Not enough graphics queues for Streamline");
				return false;
			}

			// Prefer an async compute family
			u32 compute_family = graphics_family;
			for (u32 i = 0; i < family_count; i++)
			{
				const VkQueueFlags flags = families[i].queueFlags;
				if ((flags & VK_QUEUE_COMPUTE_BIT) && !(flags & VK_QUEUE_GRAPHICS_BIT) && used[i] + out.req.compute_queues <= families[i].queueCount)
				{
					compute_family = i;
					break;
				}
			}

			if (!reserve(compute_family, out.req.compute_queues, out.compute))
			{
				sl_log.notice("Not enough compute queues for Streamline");
				return false;
			}

			if (out.req.optical_flow_queues)
			{
				for (u32 i = 0; i < family_count; i++)
				{
					if ((families[i].queueFlags & queue_optical_flow_bit) && reserve(i, out.req.optical_flow_queues, out.optical_flow))
					{
						out.native_optical_flow = true;
						break;
					}
				}

				if (!out.native_optical_flow)
				{
					sl_log.notice("No optical flow queue available; Streamline uses its fallback");
					out.optical_flow = {};
				}
			}

			return true;
		}

		void apply(device_plan& p, VkDeviceCreateInfo& info, std::vector<const char*>& extensions, std::vector<VkDeviceQueueCreateInfo>& queues)
		{
			// Extensions: storage first, pointers afterwards
			device_extensions.clear();
			for (const auto& name : p.req.device_extensions)
			{
				if (std::none_of(extensions.begin(), extensions.end(), [&](const char* e) { return name == e; }))
				{
					device_extensions.push_back(name);
				}
			}
			for (const auto& name : device_extensions)
			{
				extensions.push_back(name.c_str());
			}

			// Core features: the renderer's set plus extended storage image formats for the motion vector pass
			if (auto* features2 = find_in_chain(info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2))
			{
				reinterpret_cast<VkPhysicalDeviceFeatures2*>(features2)->features.shaderStorageImageExtendedFormats = VK_TRUE;
			}
			else
			{
				core_features = info.pEnabledFeatures ? *info.pEnabledFeatures : VkPhysicalDeviceFeatures{};
				core_features.shaderStorageImageExtendedFormats = VK_TRUE;
				info.pEnabledFeatures = &core_features;
			}

			// Vulkan 1.2 features: merged into the renderer's structure, or prepended when there is none
			if (auto* existing = find_in_chain(info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES))
			{
				merge_into(*reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(existing), p.features12);
			}
			else
			{
				features12 = p.features12;
				features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
				features12.pNext = const_cast<void*>(info.pNext);
				info.pNext = &features12;
			}

			// Vulkan 1.3 features replace the synchronization2 structure
			if (p.use_features13)
			{
				features13 = p.features13;
				features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;

				for (VkBaseOutStructure** link = reinterpret_cast<VkBaseOutStructure**>(const_cast<void**>(&info.pNext)); *link;)
				{
					if ((*link)->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES)
					{
						features13.synchronization2 |= reinterpret_cast<VkPhysicalDeviceSynchronization2Features*>(*link)->synchronization2;
						*link = (*link)->pNext;
						continue;
					}
					link = &(*link)->pNext;
				}

				features13.pNext = const_cast<void*>(info.pNext);
				info.pNext = &features13;
			}

			// Queues
			const auto add_queues = [&](const queue_slot& slot)
			{
				if (!slot.count) return;

				auto it = std::find_if(queues.begin(), queues.end(), [&](const VkDeviceQueueCreateInfo& q) { return q.queueFamilyIndex == slot.family; });
				if (it == queues.end())
				{
					VkDeviceQueueCreateInfo q{};
					q.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
					q.queueFamilyIndex = slot.family;
					it = queues.insert(queues.end(), q);
				}

				ensure(it->queueCount == slot.index);
				it->queueCount += slot.count;
				it->pQueuePriorities = priorities.data();
			};

			add_queues(p.graphics);
			add_queues(p.compute);
			add_queues(p.optical_flow);

			vk_info = {};
			vk_info.graphicsQueueFamily = p.graphics.family;
			vk_info.graphicsQueueIndex = p.graphics.index;
			vk_info.computeQueueFamily = p.compute.family;
			vk_info.computeQueueIndex = p.compute.index;
			vk_info.opticalFlowQueueFamily = p.optical_flow.family;
			vk_info.opticalFlowQueueIndex = p.optical_flow.index;
			vk_info.useNativeOpticalFlowMode = p.native_optical_flow;

			sl_log.notice("Streamline queues: graphics %u:%u+%u, compute %u:%u+%u, optical flow %s",
				p.graphics.family, p.graphics.index, p.graphics.count, p.compute.family, p.compute.index, p.compute.count,
				p.native_optical_flow ? fmt::format("%u:%u+%u", p.optical_flow.family, p.optical_flow.index, p.optical_flow.count) : std::string("none"));
		}
	};

	streamline_runtime::streamline_runtime(std::unique_ptr<impl> m)
		: m(std::move(m))
	{
	}

	streamline_runtime::~streamline_runtime()
	{
		// Normally already shut down in on_device_destroy
		m->lib.reset();
	}

	std::unique_ptr<streamline_runtime> streamline_runtime::create(const options& opts)
	{
		if (!opts.super_resolution && !opts.frame_generation)
		{
			return nullptr;
		}

		std::string error;
		auto lib = nvidia_sl::library::load({ .frame_generation = opts.frame_generation }, error);
		if (!lib)
		{
			sl_log.error("NVIDIA DLSS is not available: %s", error);
			return nullptr;
		}

		auto m = std::make_unique<impl>();
		m->lib = std::move(lib);
		m->want_super_resolution = opts.super_resolution;
		m->want_frame_generation = opts.frame_generation && m->lib->frame_generation_loaded();

		if (opts.frame_generation && !m->want_frame_generation)
		{
			sl_log.warning("DLSS Frame Generation is not available: its components are not installed");
		}

		if (!m->want_super_resolution && !m->want_frame_generation)
		{
			return nullptr;
		}

		return std::unique_ptr<streamline_runtime>(new streamline_runtime(std::move(m)));
	}

	void streamline_runtime::extend_instance(VkInstanceCreateInfo& info, std::vector<const char*>& extensions)
	{
		if (m->state != impl::stage::loaded)
		{
			return;
		}

		// All wanted features: which ones the GPU supports is only known after enumeration
		requirements req;
		if (!collect(*m->lib, feature_set(m->want_super_resolution, m->want_frame_generation), req))
		{
			m->turn_off("could not read the instance requirements");
			return;
		}

		u32 count = 0;
		vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
		std::vector<VkExtensionProperties> available(count);
		vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data());
		available.resize(count);

		for (const auto& name : req.instance_extensions)
		{
			if (std::none_of(available.begin(), available.end(), [&](const VkExtensionProperties& p) { return name == p.extensionName; }))
			{
				m->turn_off(fmt::format("instance extension %s is not available", name));
				return;
			}
		}

		m->instance_extensions.clear();
		for (const auto& name : req.instance_extensions)
		{
			if (std::none_of(extensions.begin(), extensions.end(), [&](const char* e) { return name == e; }))
			{
				m->instance_extensions.push_back(name);
			}
		}
		for (const auto& name : m->instance_extensions)
		{
			extensions.push_back(name.c_str());
		}

		// Vulkan 1.3 features can only be enabled on a 1.3 instance
		if (!req.features13.empty() && info.pApplicationInfo)
		{
			u32 version = VK_API_VERSION_1_0;
			const auto enumerate_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));

			if (enumerate_version && enumerate_version(&version) == VK_SUCCESS && version >= VK_API_VERSION_1_3)
			{
				m->app = *info.pApplicationInfo;
				m->app.apiVersion = std::max<u32>(m->app.apiVersion, VK_API_VERSION_1_3);
				info.pApplicationInfo = &m->app;
				m->api13 = true;
			}
		}

		m->state = impl::stage::instance_ready;
	}

	void streamline_runtime::select_adapter(const physical_device& gpu)
	{
		if (m->state != impl::stage::instance_ready)
		{
			return;
		}

		// For Vulkan Streamline goes by the physical device and ignores the LUID
		sl::AdapterInfo adapter{};
		adapter.vkPhysicalDevice = static_cast<VkPhysicalDevice>(gpu);

		const auto supported = [&](sl::Feature f)
		{
			const sl::Result r = m->lib->api().is_feature_supported(f, adapter);
			if (r != sl::Result::eOk)
			{
				sl_log.warning("%s is not supported on '%s': %s", feature_name(f), gpu.get_name(), nvidia_sl::result_name(r));
			}
			return r == sl::Result::eOk;
		};

		m->super_resolution = m->want_super_resolution && supported(sl::kFeatureDLSS);
		m->frame_generation = m->want_frame_generation && supported(sl::kFeatureDLSS_G) && supported(sl::kFeatureReflex) && supported(sl::kFeaturePCL);

		if (!m->super_resolution && !m->frame_generation)
		{
			m->turn_off("no requested feature is supported on this GPU");
			return;
		}

		m->state = impl::stage::adapter_ready;
	}

	void streamline_runtime::extend_device(VkPhysicalDevice gpu, VkDeviceCreateInfo& info, std::vector<const char*>& extensions, std::vector<VkDeviceQueueCreateInfo>& queues)
	{
		if (m->state != impl::stage::adapter_ready)
		{
			if (m->state != impl::stage::off)
			{
				// Instance created without hooks, or the adapter was never checked
				m->turn_off("the device was created out of order");
			}
			return;
		}

		// Frame generation needs the most; drop it first if the device cannot provide it
		const std::array<std::pair<bool, bool>, 2> attempts = {{ { m->super_resolution, m->frame_generation }, { m->super_resolution, false } }};

		for (const auto& [sr, fg] : attempts)
		{
			if (!sr && !fg)
			{
				continue;
			}

			device_plan p;
			if (m->plan(gpu, sr, fg, info, queues, p))
			{
				if (m->frame_generation && !fg)
				{
					sl_log.warning("DLSS Frame Generation is off: this device cannot provide what it needs");
				}

				m->super_resolution = sr;
				m->frame_generation = fg;
				m->apply(p, info, extensions, queues);
				m->state = impl::stage::device_extended;
				return;
			}

			if (!sr)
			{
				break;
			}
		}

		m->turn_off("the device cannot provide what the features need");
	}

	void streamline_runtime::on_device_created(VkInstance instance, VkPhysicalDevice gpu, VkDevice device)
	{
		if (m->state != impl::stage::device_extended)
		{
			return;
		}

		m->vk_info.instance = instance;
		m->vk_info.physicalDevice = gpu;
		m->vk_info.device = device;

		if (const sl::Result r = m->lib->api().set_vulkan_info(m->vk_info); r != sl::Result::eOk)
		{
			m->turn_off(fmt::format("slSetVulkanInfo failed: %s", nvidia_sl::result_name(r)));
			return;
		}

		m->state = impl::stage::active;

		if (m->frame_generation)
		{
			const auto& lib = *m->lib;
			m->reflex_set_options = lib.feature_function<PFun_slReflexSetOptions>(sl::kFeatureReflex, "slReflexSetOptions");
			m->reflex_sleep = lib.feature_function<PFun_slReflexSleep>(sl::kFeatureReflex, "slReflexSleep");
			m->pcl_set_marker = lib.feature_function<PFun_slPCLSetMarker>(sl::kFeaturePCL, "slPCLSetMarker");

			if (!m->reflex_set_options || !m->reflex_sleep || !m->pcl_set_marker)
			{
				// DLSS-G does not run without Reflex
				sl_log.error("Reflex or PCL functions are missing; DLSS Frame Generation is off");
				m->reflex_set_options = nullptr;
				m->reflex_sleep = nullptr;
				m->pcl_set_marker = nullptr;
				m->frame_generation = false;
			}
			else
			{
				// Set once, as Reflex expects; DLSS-G turns low latency on while it runs
				sl::ReflexOptions options{};
				options.mode = sl::ReflexMode::eOff;
				if (const sl::Result r = m->reflex_set_options(options); r != sl::Result::eOk)
				{
					sl_log.error("slReflexSetOptions failed: %s", nvidia_sl::result_name(r));
				}
			}
		}

		sl_log.notice("NVIDIA Streamline active: Super Resolution %s, Frame Generation %s",
			m->super_resolution ? "on" : "off", m->frame_generation ? "on" : "off");
	}

	void streamline_runtime::on_device_destroy(VkDevice)
	{
		if (m->lib)
		{
			// slShutdown before the device goes away; the swapchain and its surface are already gone
			m->state = impl::stage::off;
			m->super_resolution = false;
			m->frame_generation = false;
			m->frame = nullptr;
			m->reflex_set_options = nullptr;
			m->reflex_sleep = nullptr;
			m->pcl_set_marker = nullptr;
			m->lib.reset();
		}
	}

	const nvidia_sl::library* streamline_runtime::library() const
	{
		return m->state == impl::stage::active ? m->lib.get() : nullptr;
	}

	sl::FrameToken* streamline_runtime::frame_token()
	{
		if (m->state != impl::stage::active)
		{
			return nullptr;
		}

		if (!m->frame)
		{
			sl::FrameToken* token = nullptr;
			if (const sl::Result r = m->lib->api().get_new_frame_token(token, nullptr); r != sl::Result::eOk || !token)
			{
				sl_log.error("slGetNewFrameToken failed: %s", nvidia_sl::result_name(r));
				return nullptr;
			}
			m->frame = token;
			m->markers_sent = 0;

			// The frame starts: Reflex decides how long to wait before the renderer works on it
			if (m->reflex_sleep)
			{
				m->reflex_sleep(*token);
			}
			m->send_marker(sl::PCLMarker::eSimulationStart);
		}

		return m->frame;
	}

	void streamline_runtime::mark(frame_marker marker)
	{
		if (!m->pcl_set_marker || !frame_token())
		{
			return;
		}

		const u32 bit = 1u << static_cast<u32>(marker);
		if (m->markers_sent & bit)
		{
			return;
		}
		m->markers_sent |= bit;

		switch (marker)
		{
		case frame_marker::simulation_end: m->send_marker(sl::PCLMarker::eSimulationEnd); break;
		case frame_marker::render_submit_start: m->send_marker(sl::PCLMarker::eRenderSubmitStart); break;
		case frame_marker::render_submit_end: m->send_marker(sl::PCLMarker::eRenderSubmitEnd); break;
		case frame_marker::present_start: m->send_marker(sl::PCLMarker::ePresentStart); break;
		case frame_marker::present_end: m->send_marker(sl::PCLMarker::ePresentEnd); break;
		}
	}

	void streamline_runtime::end_frame()
	{
		m->frame = nullptr;
		m->serial++;

		if (m->pcl_set_marker)
		{
			// Next frame, including the Reflex sleep (DESIGN.md D31)
			frame_token();
		}
	}

	void streamline_runtime::set_low_latency(bool enabled)
	{
		if (!m->reflex_set_options || m->state != impl::stage::active || enabled == m->low_latency)
		{
			return;
		}

		sl::ReflexOptions options{};
		options.mode = enabled ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eOff;
		if (const sl::Result r = m->reflex_set_options(options); r != sl::Result::eOk)
		{
			sl_log.error("slReflexSetOptions failed: %s", nvidia_sl::result_name(r));
			return;
		}

		m->low_latency = enabled;
		sl_log.notice("Reflex low latency mode %s", enabled ? "on" : "off");
	}

	u64 streamline_runtime::frame_serial() const
	{
		return m->serial;
	}

	bool streamline_runtime::super_resolution_active() const
	{
		return m->state == impl::stage::active && m->super_resolution;
	}

	bool streamline_runtime::frame_generation_active() const
	{
		return m->state == impl::stage::active && m->frame_generation;
	}

	PFN_vkVoidFunction streamline_runtime::get_instance_proc(VkInstance instance, const char* name)
	{
		if (m->state != impl::stage::active || std::find(hooked_instance_procs.begin(), hooked_instance_procs.end(), name) == hooked_instance_procs.end())
		{
			return nullptr;
		}

		return m->lib->api().vk_get_instance_proc_addr(instance, name);
	}

	PFN_vkVoidFunction streamline_runtime::get_device_proc(VkDevice device, const char* name)
	{
		if (m->state != impl::stage::active || std::find(hooked_device_procs.begin(), hooked_device_procs.end(), name) == hooked_device_procs.end())
		{
			return nullptr;
		}

		return m->lib->api().vk_get_device_proc_addr(device, name);
	}

#endif
}
