#include "stdafx.h"
#include "vk_dlss_frame.h"

#include "Emu/RSX/Streamline/sl_components.h"

#ifndef HAVE_NVIDIA_STREAMLINE

namespace vk
{
	struct dlss_frame::impl {};

	dlss_frame::dlss_frame(streamline_runtime&, surface_cache_getter) {}
	dlss_frame::~dlss_frame() = default;
	bool dlss_frame::prepare(const vk::command_buffer&, vk::viewable_image*, const areau&, const size2u&) { return false; }
	void dlss_frame::request_reset() {}
	size2u dlss_frame::input_size() const { return {}; }
}

#else

#include "vk_dlss_inputs.h"
#include "vk_sl_util.h"
#include "vk_streamline.h"

#include "Emu/RSX/Utils/rsx_utils.h"
#include "Emu/system_config.h"

LOG_CHANNEL(sl_log, "NVIDIA");

namespace vk
{
	namespace
	{
		sl::float4x4 identity()
		{
			sl::float4x4 m;
			m.setRow(0, { 1.f, 0.f, 0.f, 0.f });
			m.setRow(1, { 0.f, 1.f, 0.f, 0.f });
			m.setRow(2, { 0.f, 0.f, 1.f, 0.f });
			m.setRow(3, { 0.f, 0.f, 0.f, 1.f });
			return m;
		}

		// There is no camera (DESIGN.md D28): neutral matrices, and the vectors carry all motion. The camera
		// vectors are orthonormal so DLSS-G keeps its scene change detection.
		sl::Constants make_constants(const size2u& input, bool depth_inverted, bool reset)
		{
			sl::Constants c{};
			c.cameraViewToClip = identity();
			c.clipToCameraView = identity();
			c.clipToLensClip = identity();
			c.clipToPrevClip = identity();
			c.prevClipToClip = identity();
			c.jitterOffset = { 0.f, 0.f };
			c.mvecScale = { 1.f / input.width, 1.f / input.height };
			c.cameraPinholeOffset = { 0.f, 0.f };
			c.cameraPos = { 0.f, 0.f, 0.f };
			c.cameraUp = { 0.f, 1.f, 0.f };
			c.cameraRight = { 1.f, 0.f, 0.f };
			c.cameraFwd = { 0.f, 0.f, 1.f };
			c.cameraNear = 0.1f;
			c.cameraFar = 1000.f;
			c.cameraFOV = 1.5707964f;
			c.cameraAspectRatio = f32(input.width) / input.height;
			c.depthInverted = depth_inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
			c.cameraMotionIncluded = sl::Boolean::eTrue;
			c.motionVectors3D = sl::Boolean::eFalse;
			c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
			c.orthographicProjection = sl::Boolean::eFalse;
			c.motionVectorsDilated = sl::Boolean::eFalse;
			c.motionVectorsJittered = sl::Boolean::eFalse;
			return c;
		}
	}

	struct dlss_frame::impl
	{
		streamline_runtime& runtime;
		surface_cache_getter surfaces;
		const sl::ViewportHandle viewport{ 0u };

		motion_estimator motion;
		scene_depth depth;

		size2u input{};
		size2u output{};
		dlss_motion_source motion_source = dlss_motion_source::optical_flow;
		u64 since_tag = 0;
		bool reset = true;
		bool depth_found = false;

		u64 prepared_serial = umax;
		bool prepared_ok = false;

		impl(streamline_runtime& runtime, surface_cache_getter surfaces)
			: runtime(runtime)
			, surfaces(std::move(surfaces))
		{
		}

		bool prepare(const vk::command_buffer& cmd, vk::viewable_image* color, const areau& region, const size2u& output_size)
		{
			const nvidia_sl::library* lib = runtime.library();
			sl::FrameToken* token = runtime.frame_token();
			if (!lib || !token)
			{
				return false;
			}

			const size2u new_input{ region.width(), region.height() };
			if (!new_input.width || !new_input.height)
			{
				return false;
			}

			if (new_input.width != input.width || new_input.height != input.height ||
				output_size.width != output.width || output_size.height != output.height)
			{
				input = new_input;
				output = output_size;
				reset = true;
			}

			const auto& cfg = g_cfg.video.vk.dlss;
			if (const dlss_motion_source source = cfg.motion_vectors.get(); source != motion_source)
			{
				motion_source = source;
				reset = true;
			}

			// Inputs (DESIGN.md D27)
			const bool depth_inverted = cfg.depth_inverted.get();
			vk::surface_cache* surface_cache = surfaces();
			vk::viewable_image* vectors = motion.run(cmd, color, region, motion_source == dlss_motion_source::none);
			vk::viewable_image* depth_image = depth.run(cmd, surface_cache, since_tag, input,
				surface_cache && cfg.depth_source.get() == dlss_depth_source::automatic, depth_inverted ? 0.f : 1.f);
			since_tag = rsx::get_shared_tag();

			if (!vectors || !depth_image)
			{
				reset = true;
				return false;
			}

			if (depth.found_surface() != depth_found)
			{
				depth_found = depth.found_surface();
				sl_log.notice("DLSS depth: %s", depth_found ? "scene depth surface" : "constant (no suitable depth surface)");
			}

			// Both stay untouched until the next frame's passes, which come after this frame's present
			sl::Resource depth_res = sl_util::make_resource(depth_image, sl_util::color_view(depth_image), VK_IMAGE_LAYOUT_GENERAL);
			sl::Resource vectors_res = sl_util::make_resource(vectors, sl_util::color_view(vectors), VK_IMAGE_LAYOUT_GENERAL);

			const sl::ResourceTag tags[] =
			{
				sl::ResourceTag(&depth_res, sl::kBufferTypeDepth, sl::eValidUntilPresent),
				sl::ResourceTag(&vectors_res, sl::kBufferTypeMotionVectors, sl::eValidUntilPresent),
			};

			const auto& api = lib->api();
			sl::Result r = api.set_tag_for_frame(*token, viewport, tags, ::size32(tags), sl_util::command_buffer(cmd));
			if (r == sl::Result::eOk)
			{
				r = api.set_constants(make_constants(input, depth_inverted, reset), *token, viewport);
			}

			if (r != sl::Result::eOk)
			{
				sl_log.warning("Could not tag the DLSS inputs: %s", nvidia_sl::result_name(r));
				reset = true;
				return false;
			}

			reset = false;
			return true;
		}
	};

	dlss_frame::dlss_frame(streamline_runtime& runtime, surface_cache_getter surfaces)
		: m(std::make_unique<impl>(runtime, std::move(surfaces)))
	{
	}

	dlss_frame::~dlss_frame() = default;

	bool dlss_frame::prepare(const vk::command_buffer& cmd, vk::viewable_image* color, const areau& region, const size2u& output_size)
	{
		const u64 serial = m->runtime.frame_serial();
		if (serial != m->prepared_serial)
		{
			m->prepared_serial = serial;
			m->prepared_ok = m->prepare(cmd, color, region, output_size);
		}

		return m->prepared_ok;
	}

	void dlss_frame::request_reset()
	{
		m->reset = true;
	}

	size2u dlss_frame::input_size() const
	{
		return m->input;
	}
}

#endif
