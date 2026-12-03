#pragma once

#include "../upscalers/upscaling.h"

#include <functional>
#include <memory>

namespace vk
{
	class streamline_runtime;
	class surface_cache;

	// NVIDIA DLSS Super Resolution as an output upscaler (DESIGN.md D4, D5, D28). Runs the motion vector and depth
	// passes, tags them with the display image for Streamline and evaluates DLSS into its own output image. Any
	// frame DLSS cannot process is scaled bilinearly instead, so the picture never stops.
	class dlss_upscale_pass final : public upscaler
	{
	public:
		// `surfaces` returns the current context's surface cache, or null when there is none
		using surface_cache_getter = std::function<vk::surface_cache*()>;

		dlss_upscale_pass(streamline_runtime& runtime, surface_cache_getter surfaces);
		~dlss_upscale_pass() override;

		dlss_upscale_pass(const dlss_upscale_pass&) = delete;
		dlss_upscale_pass& operator=(const dlss_upscale_pass&) = delete;

		vk::viewable_image* scale_output(
			const vk::command_buffer& cmd,
			vk::viewable_image* src,
			VkImage present_surface,
			VkImageLayout present_surface_layout,
			const VkImageBlit& request,
			rsx::flags32_t mode) override;

		struct impl;

	private:
		std::unique_ptr<impl> m;
	};
}
