#pragma once

#include "../VulkanAPI.h"

#include <vector>

namespace vk
{
	// Optional extension points for instance and device creation and for a few WSI entry points.
	// Used by the NVIDIA Streamline integration (DESIGN.md D26). An instance created without hooks, which is
	// every instance unless the renderer passes some, behaves exactly as before.
	class creation_hooks
	{
	public:
		virtual ~creation_hooks() = default;

		// Before vkCreateInstance. May append extensions and replace info.pApplicationInfo with storage it owns.
		virtual void extend_instance(VkInstanceCreateInfo& info, std::vector<const char*>& extensions) = 0;

		// Before vkCreateDevice. May append extensions, add queues or raise queue counts, and prepend structures
		// to info.pNext. Storage for anything added is owned by the hooks and lives until on_device_created.
		virtual void extend_device(VkPhysicalDevice gpu, VkDeviceCreateInfo& info, std::vector<const char*>& extensions, std::vector<VkDeviceQueueCreateInfo>& queues) = 0;

		virtual void on_device_created(VkInstance instance, VkPhysicalDevice gpu, VkDevice device) = 0;

		// Before vkDestroyDevice; the device is idle.
		virtual void on_device_destroy(VkDevice device) = 0;

		// Replacements for instance or device level entry points, or null to use the loader's.
		virtual PFN_vkVoidFunction get_instance_proc(VkInstance instance, const char* name) = 0;
		virtual PFN_vkVoidFunction get_device_proc(VkDevice device, const char* name) = 0;
	};

	template <typename T>
	T get_device_proc(creation_hooks* hooks, VkDevice device, const char* name)
	{
		PFN_vkVoidFunction fn = hooks ? hooks->get_device_proc(device, name) : nullptr;
		return reinterpret_cast<T>(fn ? fn : vkGetDeviceProcAddr(device, name));
	}

	template <typename T>
	T get_instance_proc(creation_hooks* hooks, VkInstance instance, const char* name)
	{
		PFN_vkVoidFunction fn = hooks ? hooks->get_instance_proc(instance, name) : nullptr;
		return reinterpret_cast<T>(fn ? fn : vkGetInstanceProcAddr(instance, name));
	}
}
