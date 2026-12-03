#pragma once

#include "../upscalers/upscaling.h"

#include <memory>

namespace vk
{
	class dlss_frame;
	class streamline_runtime;

	// NVIDIA DLSS Super Resolution as an output upscaler (DESIGN.md D4, D5, D28). Prepares the frame's shared inputs
	// (vk::dlss_frame), tags the display image and its own output image and evaluates DLSS. Any frame DLSS cannot
	// process is scaled bilinearly instead, so the picture never stops.
	class dlss_upscale_pass final : public upscaler
	{
	public:
		// `frame` must outlive the pass
		dlss_upscale_pass(streamline_runtime& runtime, dlss_frame& frame);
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
