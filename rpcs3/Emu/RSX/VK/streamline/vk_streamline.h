#pragma once

#include "../vkutils/creation_hooks.h"

#include <memory>

namespace nvidia_sl
{
	class library;
}

namespace sl
{
	struct FrameToken;
}

namespace vk
{
	class physical_device;

	// Frame timing markers for Reflex and PC Latency stats (DESIGN.md D31). Simulation start is sent by the
	// runtime itself when a frame begins.
	enum class frame_marker : u8
	{
		simulation_end,
		render_submit_start,
		render_submit_end,
		present_start,
		present_end,
	};

	// NVIDIA Streamline inside the Vulkan renderer (DESIGN.md D26). Implements the creation hooks: adds what
	// the features need to the instance and device, hands the device to Streamline, and routes the WSI entry
	// points through Streamline while it is active. Any failure turns Streamline off for the
	// session and the renderer continues without it.
	class streamline_runtime final : public creation_hooks
	{
	public:
		struct options
		{
			bool super_resolution = false;
			bool frame_generation = false;
		};

		// Null when nothing is wanted, the build has no Streamline support, or loading fails (logged).
		static std::unique_ptr<streamline_runtime> create(const options& opts);

		~streamline_runtime() override;

		streamline_runtime(const streamline_runtime&) = delete;
		streamline_runtime& operator=(const streamline_runtime&) = delete;

		// After enumeration, before the device is created: asks Streamline about the selected GPU.
		void select_adapter(const physical_device& gpu);

		// Valid once the device exists
		bool super_resolution_active() const;
		bool frame_generation_active() const;

		// Per frame (DESIGN.md D28). Null unless Streamline is active on the device.
		const nvidia_sl::library* library() const;

		// Token of the frame being built: a new one on the first call after end_frame(). With frame generation
		// available, starting a frame also runs the Reflex sleep and sends the simulation start marker.
		sl::FrameToken* frame_token();

		// Each marker is sent at most once per frame, in the order the frame reaches them
		void mark(frame_marker marker);

		// After the frame has been queued for presentation. With frame generation available the next frame
		// starts here, so the Reflex sleep happens before the renderer processes it.
		void end_frame();

		// Reflex low latency mode; DLSS-G needs it on while it generates frames
		void set_low_latency(bool enabled);

		// Changes at every end_frame(); identifies the frame being built
		u64 frame_serial() const;

		void extend_instance(VkInstanceCreateInfo& info, std::vector<const char*>& extensions) override;
		void extend_device(VkPhysicalDevice gpu, VkDeviceCreateInfo& info, std::vector<const char*>& extensions, std::vector<VkDeviceQueueCreateInfo>& queues) override;
		void on_device_created(VkInstance instance, VkPhysicalDevice gpu, VkDevice device) override;
		void on_device_destroy(VkDevice device) override;
		PFN_vkVoidFunction get_instance_proc(VkInstance instance, const char* name) override;
		PFN_vkVoidFunction get_device_proc(VkDevice device, const char* name) override;

		struct impl;

	private:
		explicit streamline_runtime(std::unique_ptr<impl> m);

		std::unique_ptr<impl> m;
	};
}
