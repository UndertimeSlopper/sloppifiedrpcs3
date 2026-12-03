#pragma once

#include "util/types.hpp"
#include "Utilities/geometry.h"

#include <array>
#include <memory>
#include <vector>

namespace vk
{
	class command_buffer;
	class viewable_image;
	class surface_cache;

	// Motion vectors for DLSS from consecutive frames of the display stream (DESIGN.md D1, D27).
	// Hierarchical block matching on luma: a pyramid of up to five levels, coarse to fine search with a
	// propagation pass per level, sub-pixel refinement and a median at the finest level, then a joint bilateral
	// upsample to the colour input size.
	class motion_estimator
	{
	public:
		motion_estimator();
		~motion_estimator();

		motion_estimator(const motion_estimator&) = delete;
		motion_estimator& operator=(const motion_estimator&) = delete;

		// Motion from the previous call's frame to `region` of `color`, which may be in any layout and is
		// returned in the same layout. The result is RG16F, region sized, in VK_IMAGE_LAYOUT_GENERAL, ready for
		// compute or Streamline reads: vectors in pixels from each pixel to where its content was in the previous
		// frame. Zero vectors on the first frame, after reset(), after a region size change and while
		// `zero_vectors` is set. Null if the images cannot be allocated.
		vk::viewable_image* run(const vk::command_buffer& cmd, vk::viewable_image* color, const areau& region, bool zero_vectors);

		// Forget the previous frame
		void reset();

		struct level
		{
			u32 width = 0;
			u32 height = 0;
		};

		// Level sizes for a region (finest first). Exposed for the design notes and tests.
		static std::vector<level> plan(u32 width, u32 height);

	private:
		bool allocate(u32 width, u32 height);
		void release();

		std::vector<level> m_levels;
		u32 m_width = 0;
		u32 m_height = 0;

		std::array<std::vector<std::unique_ptr<vk::viewable_image>>, 2> m_luma; // pyramids, current and previous
		std::vector<std::unique_ptr<vk::viewable_image>> m_flow;                // per level
		std::vector<std::unique_ptr<vk::viewable_image>> m_flow_scratch;        // per level, before propagation
		std::array<std::unique_ptr<vk::viewable_image>, 2> m_filtered;          // finest level after the median
		std::unique_ptr<vk::viewable_image> m_vectors;                          // output

		u32 m_current = 0;
		bool m_has_previous = false;  // m_luma[m_current ^ 1] holds the previous frame
		bool m_has_temporal = false;  // m_filtered[m_current ^ 1] holds the previous frame's flow

		// Allocation is retried only for a different size
		bool m_failed = false;
		u32 m_failed_width = 0;
		u32 m_failed_height = 0;
	};

	// Depth for DLSS: the scene depth surface of the frame picked from the surface cache (DESIGN.md D3, D27),
	// point-sampled to the colour input size, or a constant when nothing qualifies.
	class scene_depth
	{
	public:
		scene_depth();
		~scene_depth();

		scene_depth(const scene_depth&) = delete;
		scene_depth& operator=(const scene_depth&) = delete;

		// `since_tag` is the shared tag taken at the previous flip; only depth surfaces written after it qualify.
		// `region_size` is the colour input size. `far_value` fills the image when no surface is used.
		// Returns an R32F image of region size in VK_IMAGE_LAYOUT_GENERAL, or null if it cannot be allocated.
		vk::viewable_image* run(const vk::command_buffer& cmd, vk::surface_cache* surfaces, u64 since_tag, const size2u& region_size,
			bool use_surfaces, f32 far_value);

		// Whether the last run found a surface
		bool found_surface() const { return m_found; }

	private:
		std::unique_ptr<vk::viewable_image> m_depth;
		bool m_found = false;
		bool m_failed = false;
		size2u m_failed_size{};
	};
}
