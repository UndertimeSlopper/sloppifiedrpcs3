#pragma once

#include "util/types.hpp"
#include "Utilities/geometry.h"

#include "../VulkanAPI.h"

#include <memory>

namespace vk
{
	class command_buffer;
	class physical_device;
	class streamline_runtime;
	class swapchain_base;

	// DLSS Frame Generation and Multi Frame Generation (DESIGN.md D31). Streamline generates the extra frames in its
	// present hook from the presented image and the inputs vk::dlss_frame tagged. This class keeps the DLSS-G
	// options in step with the settings, the swapchain and each frame, tags where the game sits in the presented
	// image, and reads back what the GPU can do.
	class dlss_frame_generator
	{
	public:
		dlss_frame_generator(streamline_runtime& runtime, const physical_device& gpu);
		~dlss_frame_generator();

		dlss_frame_generator(const dlss_frame_generator&) = delete;
		dlss_frame_generator& operator=(const dlss_frame_generator&) = delete;

		// Selected in the settings and working on this device
		bool wanted() const;

		// False when wanted() changed since the swapchain was built: DLSS-G is switched on or off only together
		// with a new swapchain.
		bool swapchain_matches() const;

		// Around every swapchain (re)creation. Suspends DLSS-G and makes the swapchain ignore vsync while frame
		// generation is wanted.
		void before_swapchain_change(swapchain_base& swapchain);
		void after_swapchain_change(u32 image_count, const size2u& size, VkFormat format);

		// Last step before the frame is queued for presentation, on the presenting thread. `inputs_ready` when
		// vk::dlss_frame::prepare() succeeded in this frame, with `input_size` its colour region; `game_area` is where
		// the game image sits in the swapchain image.
		void before_present(const vk::command_buffer& cmd, bool inputs_ready, const size2u& input_size, const areai& game_area);

		struct impl;

	private:
		std::unique_ptr<impl> m;
	};
}
