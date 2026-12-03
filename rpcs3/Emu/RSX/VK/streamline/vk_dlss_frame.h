#pragma once

#include "util/types.hpp"
#include "Utilities/geometry.h"

#include <functional>
#include <memory>

namespace vk
{
	class command_buffer;
	class streamline_runtime;
	class surface_cache;
	class viewable_image;

	// What DLSS Super Resolution and Frame Generation share for one presented frame (DESIGN.md D27, D28, D30):
	// motion vectors and depth computed from the display image, their Streamline tags, and the frame's common
	// constants, which Streamline accepts only once per frame.
	class dlss_frame
	{
	public:
		// Returns the current context's surface cache, or null when there is none
		using surface_cache_getter = std::function<vk::surface_cache*()>;

		dlss_frame(streamline_runtime& runtime, surface_cache_getter surfaces);
		~dlss_frame();

		dlss_frame(const dlss_frame&) = delete;
		dlss_frame& operator=(const dlss_frame&) = delete;

		// `region` of `color` is the game image and `output_size` the size it is shown at; a change of either
		// starts without history. Runs once per presented frame; later calls in the same frame return the first
		// result. False if the inputs could not be produced or tagged.
		bool prepare(const vk::command_buffer& cmd, vk::viewable_image* color, const areau& region, const size2u& output_size);

		// The next frame starts without history, for example after a consumer failed in this one
		void request_reset();

		// The colour region size of the last successful prepare()
		size2u input_size() const;

		struct impl;

	private:
		std::unique_ptr<impl> m;
	};
}
