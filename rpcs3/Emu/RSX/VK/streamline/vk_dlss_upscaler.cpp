#include "stdafx.h"
#include "vk_dlss_upscaler.h"

#include "vk_streamline.h"

#include "../vkutils/image.h"

#include "Emu/RSX/Streamline/sl_components.h"

namespace vk
{
	namespace
	{
		void blit_linear(const vk::command_buffer& cmd, vk::viewable_image* src, VkImage dst, VkImageLayout dst_layout, const VkImageBlit& request)
		{
			src->push_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			vkCmdBlitImage(cmd, src->value, src->current_layout, dst, dst_layout, 1, &request, VK_FILTER_LINEAR);
			src->pop_layout(cmd);
		}
	}
}

#ifndef HAVE_NVIDIA_STREAMLINE

namespace vk
{
	struct dlss_upscale_pass::impl {};

	dlss_upscale_pass::dlss_upscale_pass(streamline_runtime&, surface_cache_getter) {}
	dlss_upscale_pass::~dlss_upscale_pass() = default;

	vk::viewable_image* dlss_upscale_pass::scale_output(const vk::command_buffer& cmd, vk::viewable_image* src, VkImage present_surface,
		VkImageLayout present_surface_layout, const VkImageBlit& request, rsx::flags32_t mode)
	{
		if (mode & UPSCALE_AND_COMMIT)
		{
			blit_linear(cmd, src, ensure(present_surface), present_surface_layout, request);
			return nullptr;
		}
		return src;
	}
}

#else

#include "vk_dlss_inputs.h"

#include "../VKRenderTargets.h"
#include "../VKResourceManager.h"
#include "../vkutils/barriers.h"
#include "../vkutils/device.h"

#include "Emu/RSX/Streamline/sl_loader.h"
#include "Emu/system_config.h"

#include <cmath>

LOG_CHANNEL(sl_log, "NVIDIA");

namespace vk
{
	namespace
	{
		struct dlss_plan
		{
			sl::DLSSMode mode = sl::DLSSMode::eOff;
			size2u output{};
		};

		// Render scale each mode is tuned for (DESIGN.md D4)
		constexpr std::pair<sl::DLSSMode, f64> scaled_modes[] =
		{
			{ sl::DLSSMode::eMaxQuality, 1.5 },
			{ sl::DLSSMode::eBalanced, 1.0 / 0.58 },
			{ sl::DLSSMode::eMaxPerformance, 2.0 },
			{ sl::DLSSMode::eUltraPerformance, 3.0 },
		};

		constexpr u32 max_upscale = 3;
		constexpr u32 failures_before_giving_up = 3;

		std::string_view mode_name(sl::DLSSMode mode)
		{
			switch (mode)
			{
			case sl::DLSSMode::eDLAA: return "DLAA";
			case sl::DLSSMode::eMaxQuality: return "Quality";
			case sl::DLSSMode::eBalanced: return "Balanced";
			case sl::DLSSMode::eMaxPerformance: return "Performance";
			case sl::DLSSMode::eUltraPerformance: return "Ultra Performance";
			case sl::DLSSMode::eUltraQuality: return "Ultra Quality";
			default: return "Off";
			}
		}

		sl::DLSSPreset to_sl_preset(dlss_preset preset)
		{
			switch (preset)
			{
			case dlss_preset::j: return sl::DLSSPreset::ePresetJ;
			case dlss_preset::k: return sl::DLSSPreset::ePresetK;
			case dlss_preset::l: return sl::DLSSPreset::ePresetL;
			case dlss_preset::m: return sl::DLSSPreset::ePresetM;
			case dlss_preset::automatic:
			default: return sl::DLSSPreset::eDefault;
			}
		}

		bool same_options(const sl::DLSSOptions& a, const sl::DLSSOptions& b)
		{
			return a.mode == b.mode && a.outputWidth == b.outputWidth && a.outputHeight == b.outputHeight &&
				a.colorBuffersHDR == b.colorBuffersHDR && a.dlaaPreset == b.dlaaPreset && a.qualityPreset == b.qualityPreset &&
				a.balancedPreset == b.balancedPreset && a.performancePreset == b.performancePreset &&
				a.ultraPerformancePreset == b.ultraPerformancePreset && a.ultraQualityPreset == b.ultraQualityPreset;
		}

		sl::Resource make_resource(vk::viewable_image* image, const vk::image_view* view, VkImageLayout layout)
		{
			sl::Resource r(sl::ResourceType::eTex2d,
				reinterpret_cast<void*>(image->value),
				image->memory ? reinterpret_cast<void*>(image->memory->get_vk_device_memory()) : nullptr,
				reinterpret_cast<void*>(view->value),
				static_cast<u32>(layout));
			r.width = image->width();
			r.height = image->height();
			r.nativeFormat = static_cast<u32>(image->format());
			r.mipLevels = image->mipmaps();
			r.arrayLayers = image->layers();
			r.flags = image->info.flags;
			r.usage = image->info.usage;
			return r;
		}

		sl::float4x4 identity()
		{
			sl::float4x4 m;
			m.setRow(0, { 1.f, 0.f, 0.f, 0.f });
			m.setRow(1, { 0.f, 1.f, 0.f, 0.f });
			m.setRow(2, { 0.f, 0.f, 1.f, 0.f });
			m.setRow(3, { 0.f, 0.f, 0.f, 1.f });
			return m;
		}

		// There is no camera (DESIGN.md D28): neutral matrices, and the vectors carry all motion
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

		void full_barrier(const vk::command_buffer& cmd)
		{
			vk::insert_global_memory_barrier(cmd);
		}
	}

	struct dlss_upscale_pass::impl
	{
		streamline_runtime& runtime;
		surface_cache_getter surfaces;
		const sl::ViewportHandle viewport{ 0u };

		motion_estimator motion;
		scene_depth depth;
		std::unique_ptr<vk::viewable_image> output;

		PFun_slDLSSSetOptions* set_options = nullptr;
		PFun_slDLSSGetOptimalSettings* get_optimal_settings = nullptr;

		sl::DLSSOptions options{};
		bool options_valid = false;

		dlss_plan plan{};
		size2u plan_input{};
		size2u plan_requested{};

		dlss_motion_source motion_source = dlss_motion_source::optical_flow;
		u64 since_tag = 0;
		bool reset = true;
		bool depth_found = false;
		u32 failures = 0;
		bool failed = false;

		impl(streamline_runtime& runtime, surface_cache_getter surfaces)
			: runtime(runtime)
			, surfaces(std::move(surfaces))
		{
			if (const nvidia_sl::library* lib = runtime.library())
			{
				set_options = lib->feature_function<PFun_slDLSSSetOptions>(sl::kFeatureDLSS, "slDLSSSetOptions");
				get_optimal_settings = lib->feature_function<PFun_slDLSSGetOptimalSettings>(sl::kFeatureDLSS, "slDLSSGetOptimalSettings");
			}

			if (!set_options || !get_optimal_settings)
			{
				sl_log.error("DLSS Super Resolution functions are missing; scaling bilinearly");
				failed = true;
			}
		}

		bool input_fits(sl::DLSSMode mode, const size2u& out, const size2u& input) const
		{
			sl::DLSSOptions o{};
			o.mode = mode;
			o.outputWidth = out.width;
			o.outputHeight = out.height;

			sl::DLSSOptimalSettings s{};
			if (get_optimal_settings(o, s) != sl::Result::eOk)
			{
				return false;
			}

			if (!s.renderWidthMax || !s.renderHeightMax)
			{
				// No dynamic range reported: only the optimal size is known to work
				return input.width == s.optimalRenderWidth && input.height == s.optimalRenderHeight;
			}

			return input.width >= s.renderWidthMin && input.width <= s.renderWidthMax &&
				input.height >= s.renderHeightMin && input.height <= s.renderHeightMax;
		}

		// DESIGN.md D4: up to 3x per axis, never below the input; the mode whose scale is nearest the actual ratio
		// and accepts this input size. DLAA when the ratio is near 1 or no mode accepts it.
		dlss_plan choose(const size2u& input, const size2u& requested) const
		{
			const dlss_plan dlaa{ sl::DLSSMode::eDLAA, input };

			const size2u out
			{
				std::clamp(requested.width, input.width, input.width * max_upscale),
				std::clamp(requested.height, input.height, input.height * max_upscale)
			};

			const f64 ratio = std::sqrt(f64(out.width) / input.width * f64(out.height) / input.height);
			if (ratio < std::sqrt(scaled_modes[0].second))
			{
				return dlaa;
			}

			std::array<std::pair<f64, sl::DLSSMode>, std::size(scaled_modes)> order;
			for (usz i = 0; i < order.size(); ++i)
			{
				order[i] = { std::abs(std::log(scaled_modes[i].second / ratio)), scaled_modes[i].first };
			}
			std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

			for (const auto& [distance, mode] : order)
			{
				if (input_fits(mode, out, input))
				{
					return { mode, out };
				}
			}

			sl_log.warning("No DLSS mode accepts %ux%u for %ux%u; using DLAA", input.width, input.height, out.width, out.height);
			return dlaa;
		}

		bool ensure_output(const size2u& size)
		{
			if (output && output->width() == size.width && output->height() == size.height)
			{
				return true;
			}

			if (output)
			{
				vk::get_resource_manager()->dispose(output);
			}

			const auto pdev = vk::get_current_renderer();
			constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;

			for (VkFormat format : { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM })
			{
				if ((pdev->get_format_properties(format).optimalTilingFeatures & required) != required)
				{
					continue;
				}

				output = std::make_unique<vk::viewable_image>(
					*pdev,
					pdev->get_memory_mapping().device_local,
					VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
					VK_IMAGE_TYPE_2D,
					format,
					size.width, size.height, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
					VK_IMAGE_LAYOUT_UNDEFINED,
					VK_IMAGE_TILING_OPTIMAL,
					VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
					VK_IMAGE_CREATE_ALLOW_NULL_RPCS3,
					VMM_ALLOCATION_POOL_SWAPCHAIN,
					RSX_FORMAT_CLASS_COLOR);

				if (output->value)
				{
					return true;
				}

				output.reset();
				break;
			}

			sl_log.error("Could not allocate the DLSS output image (%ux%u)", size.width, size.height);
			return false;
		}

		void frame_failed(std::string_view what, sl::Result r)
		{
			reset = true;
			if (++failures >= failures_before_giving_up)
			{
				sl_log.error("%s failed: %s. DLSS is off until the window or the scaling mode changes; scaling bilinearly", what, nvidia_sl::result_name(r));
				failed = true;
			}
			else
			{
				sl_log.warning("%s failed: %s", what, nvidia_sl::result_name(r));
			}
		}

		// The DLSS output, or null to scale bilinearly this frame
		vk::viewable_image* evaluate(const vk::command_buffer& cmd, vk::viewable_image* src, const VkImageBlit& request)
		{
			if (failed)
			{
				return nullptr;
			}

			const nvidia_sl::library* lib = runtime.library();
			sl::FrameToken* token = runtime.frame_token();
			if (!lib || !token)
			{
				return nullptr;
			}

			areau region;
			region.x1 = std::min<u32>(std::max(std::min(request.srcOffsets[0].x, request.srcOffsets[1].x), 0), src->width());
			region.x2 = std::min<u32>(std::max(std::max(request.srcOffsets[0].x, request.srcOffsets[1].x), 0), src->width());
			region.y1 = std::min<u32>(std::max(std::min(request.srcOffsets[0].y, request.srcOffsets[1].y), 0), src->height());
			region.y2 = std::min<u32>(std::max(std::max(request.srcOffsets[0].y, request.srcOffsets[1].y), 0), src->height());

			const size2u input{ region.width(), region.height() };
			const size2u requested{ static_cast<u32>(std::abs(request.dstOffsets[1].x - request.dstOffsets[0].x)), static_cast<u32>(std::abs(request.dstOffsets[1].y - request.dstOffsets[0].y)) };
			if (!input.width || !input.height || !requested.width || !requested.height)
			{
				return nullptr;
			}

			if (input != plan_input || requested != plan_requested)
			{
				plan = choose(input, requested);
				plan_input = input;
				plan_requested = requested;
				reset = true;
				sl_log.notice("DLSS Super Resolution: %ux%u -> %ux%u (%s), window area %ux%u",
					input.width, input.height, plan.output.width, plan.output.height, mode_name(plan.mode), requested.width, requested.height);
			}

			// Inputs (DESIGN.md D27)
			const auto& cfg = g_cfg.video.vk.dlss;
			const dlss_motion_source new_motion_source = cfg.motion_vectors.get();
			if (new_motion_source != motion_source)
			{
				motion_source = new_motion_source;
				reset = true;
			}

			const bool depth_inverted = cfg.depth_inverted.get();
			vk::surface_cache* surface_cache = surfaces();
			vk::viewable_image* vectors = motion.run(cmd, src, region, motion_source == dlss_motion_source::none);
			vk::viewable_image* depth_image = depth.run(cmd, surface_cache, since_tag, input,
				surface_cache && cfg.depth_source.get() == dlss_depth_source::automatic, depth_inverted ? 0.f : 1.f);
			since_tag = rsx::get_shared_tag();

			if (!vectors || !depth_image || !ensure_output(plan.output))
			{
				return nullptr;
			}

			if (depth.found_surface() != depth_found)
			{
				depth_found = depth.found_surface();
				sl_log.notice("DLSS depth: %s", depth_found ? "scene depth surface" : "constant (no suitable depth surface)");
			}

			// Options, only when they change
			sl::DLSSOptions o{};
			o.mode = plan.mode;
			o.outputWidth = plan.output.width;
			o.outputHeight = plan.output.height;
			o.colorBuffersHDR = sl::Boolean::eFalse;
			const sl::DLSSPreset preset = to_sl_preset(cfg.preset.get());
			o.dlaaPreset = o.qualityPreset = o.balancedPreset = o.performancePreset = o.ultraPerformancePreset = o.ultraQualityPreset = preset;

			if (!options_valid || !same_options(o, options))
			{
				if (const sl::Result r = set_options(viewport, o); r != sl::Result::eOk)
				{
					options_valid = false;
					frame_failed("slDLSSSetOptions", r);
					return nullptr;
				}

				options = o;
				options_valid = true;
			}

			// Streamline reads and writes everything in GENERAL
			src->push_layout(cmd, VK_IMAGE_LAYOUT_GENERAL);
			if (output->current_layout != VK_IMAGE_LAYOUT_GENERAL)
			{
				output->change_layout(cmd, VK_IMAGE_LAYOUT_GENERAL);
			}
			full_barrier(cmd);

			const auto identity_remap = rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY);
			sl::Resource color_res = make_resource(src, src->get_view(identity_remap, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL);
			sl::Resource output_res = make_resource(output.get(), output->get_view(identity_remap, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL);
			sl::Resource depth_res = make_resource(depth_image, depth_image->get_view(identity_remap, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL);
			sl::Resource vectors_res = make_resource(vectors, vectors->get_view(identity_remap, VK_IMAGE_ASPECT_COLOR_BIT), VK_IMAGE_LAYOUT_GENERAL);

			sl::Extent color_extent{};
			color_extent.top = region.y1;
			color_extent.left = region.x1;
			color_extent.width = input.width;
			color_extent.height = input.height;

			// Depth and vectors stay untouched until the next frame's passes, after this frame's present
			const sl::ResourceTag tags[] =
			{
				sl::ResourceTag(&color_res, sl::kBufferTypeScalingInputColor, sl::eValidUntilEvaluate, &color_extent),
				sl::ResourceTag(&output_res, sl::kBufferTypeScalingOutputColor, sl::eValidUntilEvaluate),
				sl::ResourceTag(&depth_res, sl::kBufferTypeDepth, sl::eValidUntilPresent),
				sl::ResourceTag(&vectors_res, sl::kBufferTypeMotionVectors, sl::eValidUntilPresent),
			};

			const auto& api = lib->api();
			sl::CommandBuffer* sl_cmd = static_cast<VkCommandBuffer>(cmd);

			sl::Result r = api.set_tag_for_frame(*token, viewport, tags, ::size32(tags), sl_cmd);
			if (r == sl::Result::eOk)
			{
				r = api.set_constants(make_constants(input, depth_inverted, reset), *token, viewport);
			}

			if (r == sl::Result::eOk)
			{
				const sl::BaseStructure* inputs[] = { &viewport };
				r = api.evaluate_feature(sl::kFeatureDLSS, *token, inputs, ::size32(inputs), sl_cmd);

				// Streamline recorded its own pipeline and descriptor bindings
				cmd.clear_state_cache();
			}

			full_barrier(cmd);
			src->pop_layout(cmd);

			if (r != sl::Result::eOk)
			{
				frame_failed("DLSS Super Resolution", r);
				return nullptr;
			}

			failures = 0;
			reset = false;
			return output.get();
		}
	};

	dlss_upscale_pass::dlss_upscale_pass(streamline_runtime& runtime, surface_cache_getter surfaces)
		: m(std::make_unique<impl>(runtime, std::move(surfaces)))
	{
	}

	dlss_upscale_pass::~dlss_upscale_pass()
	{
		if (m->options_valid)
		{
			if (const nvidia_sl::library* lib = m->runtime.library())
			{
				// DLSS resources may still be in use by submitted frames
				vk::get_current_renderer()->wait_idle();
				lib->api().free_resources(sl::kFeatureDLSS, m->viewport);
			}
		}
	}

	vk::viewable_image* dlss_upscale_pass::scale_output(const vk::command_buffer& cmd, vk::viewable_image* src, VkImage present_surface,
		VkImageLayout present_surface_layout, const VkImageBlit& request, rsx::flags32_t mode)
	{
		// One evaluation per frame: the history belongs to a single view. Stereo output never selects DLSS today.
		vk::viewable_image* out = (mode & UPSCALE_RIGHT_VIEW) ? nullptr : m->evaluate(cmd, src, request);

		if (!(mode & UPSCALE_AND_COMMIT))
		{
			return out ? out : src;
		}

		ensure(present_surface);
		if (!out)
		{
			blit_linear(cmd, src, present_surface, present_surface_layout, request);
			return nullptr;
		}

		// The output covers the source region; any remaining stretch is a linear blit, mirroring preserved
		VkImageBlit blit = request;
		blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		blit.srcOffsets[0] = { 0, 0, 0 };
		blit.srcOffsets[1] = { static_cast<s32>(out->width()), static_cast<s32>(out->height()), 1 };
		if (request.srcOffsets[0].x > request.srcOffsets[1].x)
		{
			std::swap(blit.srcOffsets[0].x, blit.srcOffsets[1].x);
		}
		if (request.srcOffsets[0].y > request.srcOffsets[1].y)
		{
			std::swap(blit.srcOffsets[0].y, blit.srcOffsets[1].y);
		}

		blit_linear(cmd, out, present_surface, present_surface_layout, blit);
		return nullptr;
	}
}

#endif
