#include "stdafx.h"
#include "vk_dlss_inputs.h"

#include "../VKCompute.h"
#include "../VKRenderTargets.h"
#include "../VKResourceManager.h"
#include "../vkutils/barriers.h"
#include "../vkutils/image.h"
#include "../vkutils/sampler.h"

#include <cmath>

LOG_CHANNEL(sl_log, "NVIDIA");

namespace vk
{
	namespace
	{
		const char* const motion_estimation_glsl =
#include "shaders/motion_estimation.glsl"
			;

		const char* const scene_depth_glsl =
#include "shaders/scene_depth.glsl"
			;

		// Tuning, checked against synthetic sequences on a software rasterizer (DESIGN.md D27)
		constexpr u32 max_working_size = 960;  // the finest level is at most this wide or high
		constexpr u32 max_levels = 5;
		constexpr u32 min_coarse_size = 32;    // no level smaller than this is added
		constexpr s32 coarse_radius = 4;       // exhaustive search around zero at the coarsest level
		constexpr f32 distance_lambda = 0.02f;
		constexpr f32 zero_bias = 0.05f;
		constexpr f32 range_weight = 50.f;     // 1 / (2 * 0.1^2) on luma

		enum search_flags : s32
		{
			guide_valid = 1,
			subpixel = 2,
			guide_candidates_only = 4,
		};

		// Push constant blocks, std430 as declared in the shaders
		struct reduce_params
		{
			f32 origin[2];
			f32 footprint[2];
			f32 inv_source_size[2];
			s32 dest_size[2];
		};

		struct search_params
		{
			s32 size[2];
			s32 guide_size[2];
			f32 guide_scale[2];
			s32 radius;
			s32 flags;
			f32 lambda;
			f32 zero_bias;
		};

		struct median_params
		{
			s32 size[2];
		};

		struct upsample_params
		{
			s32 origin[2];
			s32 size[2];
			s32 flow_size[2];
			f32 flow_to_pixels[2];
			f32 range_weight;
			s32 zero_vectors;
		};

		struct depth_params
		{
			f32 scale[2];
			s32 depth_size[2];
			s32 size[2];
			f32 constant_value;
			s32 use_constant;
		};

		// A compute pass over images: `sampled` combined image samplers at bindings 0 to sampled - 1 and one storage
		// image after them.
		class image_pass : public compute_task
		{
			u32 m_sampled_count;
			VkFilter m_filter;
			std::unique_ptr<vk::sampler> m_sampler;
			std::array<const vk::image_view*, 4> m_inputs{};
			const vk::image_view* m_output = nullptr;

		protected:
			image_pass(const char* source, const char* pass_define, u32 sampled_count, u32 push_size, VkFilter filter = VK_FILTER_LINEAR)
				: m_sampled_count(sampled_count)
				, m_filter(filter)
			{
				ensure(sampled_count <= m_inputs.size());

				m_src = "#version 450\n";
				if (pass_define)
				{
					m_src += fmt::format("#define %s 1\n", pass_define);
				}
				m_src += source;

				ssbo_count = 0;
				use_push_constants = true;
				push_constants_size = push_size;

				create();
			}

			std::vector<glsl::program_input> get_inputs() override
			{
				auto result = compute_task::get_inputs();
				for (u32 i = 0; i < m_sampled_count; ++i)
				{
					result.push_back(glsl::program_input::make(::glsl::program_domain::glsl_compute_program,
						fmt::format("Input%u", i), glsl::input_type_texture, 0, i));
				}

				result.push_back(glsl::program_input::make(::glsl::program_domain::glsl_compute_program,
					"Output", glsl::input_type_storage_texture, 0, m_sampled_count));
				return result;
			}

			void bind_resources(const vk::command_buffer& /*cmd*/) override
			{
				if (!m_sampler)
				{
					m_sampler = std::make_unique<vk::sampler>(*vk::get_current_renderer(),
						VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
						VK_FALSE, 0.f, 1.f, 0.f, 0.f, m_filter, m_filter, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
				}

				for (u32 i = 0; i < m_sampled_count; ++i)
				{
					m_program->bind_uniform({ *m_inputs[i], *m_sampler }, 0, i);
				}

				m_program->bind_uniform({ *m_output }, 0, m_sampled_count);
			}

		public:
			template <typename Params>
			void run(const vk::command_buffer& cmd, std::initializer_list<const vk::image_view*> inputs, const vk::image_view* output,
				const Params& params, u32 width, u32 height)
			{
				ensure(inputs.size() == m_sampled_count && sizeof(Params) == push_constants_size);

				std::copy(inputs.begin(), inputs.end(), m_inputs.begin());
				m_output = output;

				if (!m_program)
				{
					load_program(cmd);
				}

				vkCmdPushConstants(cmd, m_program->layout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, push_constants_size, &params);
				compute_task::run(cmd, utils::aligned_div(width, 8u), utils::aligned_div(height, 8u), 1);
			}
		};

		struct luma_pass : image_pass
		{
			luma_pass() : image_pass(motion_estimation_glsl, "PASS_LUMA", 1, sizeof(reduce_params)) {}
		};

		struct reduce_pass : image_pass
		{
			reduce_pass() : image_pass(motion_estimation_glsl, "PASS_REDUCE", 1, sizeof(reduce_params)) {}
		};

		struct search_pass : image_pass
		{
			search_pass() : image_pass(motion_estimation_glsl, "PASS_SEARCH", 3, sizeof(search_params)) {}
		};

		struct median_pass : image_pass
		{
			median_pass() : image_pass(motion_estimation_glsl, "PASS_MEDIAN", 1, sizeof(median_params)) {}
		};

		struct upsample_pass : image_pass
		{
			upsample_pass() : image_pass(motion_estimation_glsl, "PASS_UPSAMPLE", 3, sizeof(upsample_params)) {}
		};

		struct depth_pass : image_pass
		{
			// Depth formats need not support linear filtering; the shader only fetches
			depth_pass() : image_pass(scene_depth_glsl, nullptr, 1, sizeof(depth_params), VK_FILTER_NEAREST) {}
		};

		const vk::image_view* color_view(vk::viewable_image* image)
		{
			return image->get_view(rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY), VK_IMAGE_ASPECT_COLOR_BIT);
		}

		std::unique_ptr<vk::viewable_image> make_image(VkFormat format, u32 width, u32 height)
		{
			const auto pdev = vk::get_current_renderer();

			constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
			if ((pdev->get_format_properties(format).optimalTilingFeatures & required) != required)
			{
				sl_log.error("Format %d cannot be used as a storage image", static_cast<int>(format));
				return {};
			}

			auto image = std::make_unique<vk::viewable_image>(
				*pdev,
				pdev->get_memory_mapping().device_local,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				VK_IMAGE_TYPE_2D,
				format,
				width, height, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
				VK_IMAGE_LAYOUT_UNDEFINED,
				VK_IMAGE_TILING_OPTIMAL,
				VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
				VK_IMAGE_CREATE_ALLOW_NULL_RPCS3,
				VMM_ALLOCATION_POOL_SWAPCHAIN,
				RSX_FORMAT_CLASS_COLOR);

			if (!image->value)
			{
				return {};
			}

			return image;
		}

		void dispose(std::unique_ptr<vk::viewable_image>& image)
		{
			if (image)
			{
				vk::get_resource_manager()->dispose(image);
			}
		}

		void make_general(const vk::command_buffer& cmd, vk::viewable_image* image)
		{
			if (image->current_layout != VK_IMAGE_LAYOUT_GENERAL)
			{
				image->change_layout(cmd, VK_IMAGE_LAYOUT_GENERAL);
			}
		}

		// Between passes of the chain
		void compute_barrier(const vk::command_buffer& cmd)
		{
			vk::insert_global_memory_barrier(cmd,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
		}
	}

	// ---- motion_estimator ----

	motion_estimator::motion_estimator() = default;
	motion_estimator::~motion_estimator() = default;

	std::vector<motion_estimator::level> motion_estimator::plan(u32 width, u32 height)
	{
		std::vector<level> levels;
		if (!width || !height)
		{
			return levels;
		}

		const u32 factor = std::max(1u, utils::aligned_div(std::max(width, height), max_working_size));
		levels.push_back({ utils::aligned_div(width, factor), utils::aligned_div(height, factor) });

		while (levels.size() < max_levels && std::min(levels.back().width, levels.back().height) >= min_coarse_size)
		{
			levels.push_back({ utils::aligned_div(levels.back().width, 2u), utils::aligned_div(levels.back().height, 2u) });
		}

		return levels;
	}

	void motion_estimator::release()
	{
		for (auto& pyramid : m_luma)
		{
			for (auto& image : pyramid)
			{
				dispose(image);
			}
			pyramid.clear();
		}

		for (auto* list : { &m_flow, &m_flow_scratch })
		{
			for (auto& image : *list)
			{
				dispose(image);
			}
			list->clear();
		}

		dispose(m_filtered[0]);
		dispose(m_filtered[1]);
		dispose(m_vectors);

		m_levels.clear();
		m_width = m_height = 0;
		reset();
	}

	bool motion_estimator::allocate(u32 width, u32 height)
	{
		release();

		m_levels = plan(width, height);

		bool ok = true;
		const auto add = [&](std::unique_ptr<vk::viewable_image> image) -> std::unique_ptr<vk::viewable_image>
		{
			ok = ok && image;
			return image;
		};

		for (const level& l : m_levels)
		{
			m_luma[0].push_back(add(make_image(VK_FORMAT_R32_SFLOAT, l.width, l.height)));
			m_luma[1].push_back(add(make_image(VK_FORMAT_R32_SFLOAT, l.width, l.height)));
			m_flow.push_back(add(make_image(VK_FORMAT_R16G16B16A16_SFLOAT, l.width, l.height)));
			m_flow_scratch.push_back(add(make_image(VK_FORMAT_R16G16B16A16_SFLOAT, l.width, l.height)));
		}

		m_filtered[0] = add(make_image(VK_FORMAT_R16G16B16A16_SFLOAT, m_levels[0].width, m_levels[0].height));
		m_filtered[1] = add(make_image(VK_FORMAT_R16G16B16A16_SFLOAT, m_levels[0].width, m_levels[0].height));

		// RG16F storage needs shaderStorageImageExtendedFormats, which streamline_runtime enables
		m_vectors = add(make_image(VK_FORMAT_R16G16_SFLOAT, width, height));

		if (!ok)
		{
			sl_log.error("Could not allocate the motion vector images for %ux%u", width, height);
			release();
			return false;
		}

		m_width = width;
		m_height = height;

		std::string sizes;
		for (const level& l : m_levels)
		{
			fmt::append(sizes, " %ux%u", l.width, l.height);
		}
		sl_log.notice("Motion vectors for %ux%u, levels:%s", width, height, sizes);
		return true;
	}

	void motion_estimator::reset()
	{
		m_has_previous = false;
		m_has_temporal = false;
	}

	vk::viewable_image* motion_estimator::run(const vk::command_buffer& cmd, vk::viewable_image* color, const areau& region, bool zero_vectors)
	{
		const u32 width = region.width();
		const u32 height = region.height();
		if (!width || !height || region.x2 > color->width() || region.y2 > color->height())
		{
			return nullptr;
		}

		if (width != m_width || height != m_height)
		{
			if (m_failed && width == m_failed_width && height == m_failed_height)
			{
				return nullptr;
			}

			m_failed = !allocate(width, height);
			if (m_failed)
			{
				m_failed_width = width;
				m_failed_height = height;
				return nullptr;
			}
		}

		const u32 levels = ::size32(m_levels);
		const u32 cur = m_current;
		const u32 prev = cur ^ 1;
		const level& l0 = m_levels[0];

		// Earlier readers of these images (last frame's chain, Streamline) finish first
		vk::insert_global_memory_barrier(cmd,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

		for (u32 k = 0; k < levels; ++k)
		{
			make_general(cmd, m_luma[0][k].get());
			make_general(cmd, m_luma[1][k].get());
			make_general(cmd, m_flow[k].get());
			make_general(cmd, m_flow_scratch[k].get());
		}
		make_general(cmd, m_filtered[0].get());
		make_general(cmd, m_filtered[1].get());
		make_general(cmd, m_vectors.get());

		color->push_layout(cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

		bool searched = false;
		if (!zero_vectors)
		{
			// Luma pyramid of this frame
			const reduce_params luma_params
			{
				.origin = { f32(region.x1), f32(region.y1) },
				.footprint = { f32(width) / l0.width, f32(height) / l0.height },
				.inv_source_size = { 1.f / color->width(), 1.f / color->height() },
				.dest_size = { s32(l0.width), s32(l0.height) },
			};
			vk::get_compute_task<luma_pass>()->run(cmd, { color_view(color) }, color_view(m_luma[cur][0].get()), luma_params, l0.width, l0.height);
			compute_barrier(cmd);

			for (u32 k = 1; k < levels; ++k)
			{
				const level& src = m_levels[k - 1];
				const level& dst = m_levels[k];
				const reduce_params params
				{
					.origin = { 0.f, 0.f },
					.footprint = { f32(src.width) / dst.width, f32(src.height) / dst.height },
					.inv_source_size = { 1.f / src.width, 1.f / src.height },
					.dest_size = { s32(dst.width), s32(dst.height) },
				};
				vk::get_compute_task<reduce_pass>()->run(cmd, { color_view(m_luma[cur][k - 1].get()) }, color_view(m_luma[cur][k].get()), params, dst.width, dst.height);
				compute_barrier(cmd);
			}

			if (m_has_previous)
			{
				auto search = vk::get_compute_task<search_pass>();

				// Coarse to fine. Each level runs a guided search into the scratch image, then a propagation pass
				// that lets every pixel adopt a better vector from its neighbours.
				for (u32 k = levels; k-- > 0;)
				{
					const level& l = m_levels[k];
					const bool coarsest = (k == levels - 1);

					search_params params{};
					params.size[0] = s32(l.width);
					params.size[1] = s32(l.height);
					params.lambda = distance_lambda;
					params.zero_bias = zero_bias;

					vk::viewable_image* guide;
					if (coarsest)
					{
						// Last frame's flow, as extra candidates only
						guide = m_filtered[prev].get();
						params.guide_size[0] = s32(l0.width);
						params.guide_size[1] = s32(l0.height);
						params.guide_scale[0] = f32(l.width) / l0.width;
						params.guide_scale[1] = f32(l.height) / l0.height;
						params.radius = coarse_radius;
						params.flags = m_has_temporal ? (guide_valid | guide_candidates_only) : 0;
					}
					else
					{
						const level& coarser = m_levels[k + 1];
						guide = m_flow[k + 1].get();
						params.guide_size[0] = s32(coarser.width);
						params.guide_size[1] = s32(coarser.height);
						params.guide_scale[0] = f32(l.width) / coarser.width;
						params.guide_scale[1] = f32(l.height) / coarser.height;
						params.radius = 0;
						params.flags = guide_valid;
					}

					search->run(cmd, { color_view(m_luma[cur][k].get()), color_view(m_luma[prev][k].get()), color_view(guide) },
						color_view(m_flow_scratch[k].get()), params, l.width, l.height);
					compute_barrier(cmd);

					search_params propagate = params;
					propagate.guide_size[0] = s32(l.width);
					propagate.guide_size[1] = s32(l.height);
					propagate.guide_scale[0] = propagate.guide_scale[1] = 1.f;
					propagate.radius = 0;
					propagate.flags = guide_valid | (k == 0 ? subpixel : 0);

					search->run(cmd, { color_view(m_luma[cur][k].get()), color_view(m_luma[prev][k].get()), color_view(m_flow_scratch[k].get()) },
						color_view(m_flow[k].get()), propagate, l.width, l.height);
					compute_barrier(cmd);
				}

				const median_params median{ .size = { s32(l0.width), s32(l0.height) } };
				vk::get_compute_task<median_pass>()->run(cmd, { color_view(m_flow[0].get()) }, color_view(m_filtered[cur].get()), median, l0.width, l0.height);
				compute_barrier(cmd);

				searched = true;
			}
		}

		const upsample_params up
		{
			.origin = { s32(region.x1), s32(region.y1) },
			.size = { s32(width), s32(height) },
			.flow_size = { s32(l0.width), s32(l0.height) },
			.flow_to_pixels = { f32(width) / l0.width, f32(height) / l0.height },
			.range_weight = range_weight,
			.zero_vectors = searched ? 0 : 1,
		};
		vk::get_compute_task<upsample_pass>()->run(cmd, { color_view(color), color_view(m_luma[cur][0].get()), color_view(m_filtered[cur].get()) },
			color_view(m_vectors.get()), up, width, height);

		color->pop_layout(cmd);

		// Visible to whatever reads the vectors next
		vk::insert_global_memory_barrier(cmd,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);

		if (zero_vectors)
		{
			reset();
		}
		else
		{
			m_has_temporal = searched;
			m_has_previous = true;
			m_current = prev;
		}

		return m_vectors.get();
	}

	// ---- scene_depth ----

	scene_depth::scene_depth() = default;
	scene_depth::~scene_depth() = default;

	vk::viewable_image* scene_depth::run(const vk::command_buffer& cmd, vk::surface_cache* surfaces, u64 since_tag, const size2u& region_size,
		bool use_surfaces, f32 far_value)
	{
		if (!region_size.width || !region_size.height)
		{
			return nullptr;
		}

		if (!m_depth || m_depth->width() != region_size.width || m_depth->height() != region_size.height)
		{
			if (m_failed && m_failed_size.width == region_size.width && m_failed_size.height == region_size.height)
			{
				return nullptr;
			}

			dispose(m_depth);
			m_depth = make_image(VK_FORMAT_R32_SFLOAT, region_size.width, region_size.height);
			m_failed = !m_depth;
			if (m_failed)
			{
				m_failed_size = region_size;
				sl_log.error("Could not allocate the depth image for %ux%u", region_size.width, region_size.height);
				return nullptr;
			}
		}

		vk::viewable_image* source = (use_surfaces && surfaces) ? surfaces->find_scene_depth(since_tag, region_size.width, region_size.height) : nullptr;
		m_found = !!source;

		vk::insert_global_memory_barrier(cmd,
			VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT);
		make_general(cmd, m_depth.get());

		depth_params params{};
		params.size[0] = s32(region_size.width);
		params.size[1] = s32(region_size.height);
		params.constant_value = far_value;

		const vk::image_view* input = color_view(m_depth.get()); // bound but not read when the constant is used
		if (source)
		{
			source->push_layout(cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
			input = source->get_view(rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY), VK_IMAGE_ASPECT_DEPTH_BIT);

			params.scale[0] = f32(source->width()) / region_size.width;
			params.scale[1] = f32(source->height()) / region_size.height;
			params.depth_size[0] = s32(source->width());
			params.depth_size[1] = s32(source->height());
			params.use_constant = 0;
		}
		else
		{
			params.scale[0] = params.scale[1] = 1.f;
			params.depth_size[0] = params.depth_size[1] = 1;
			params.use_constant = 1;
		}

		vk::get_compute_task<depth_pass>()->run(cmd, { input }, color_view(m_depth.get()), params, region_size.width, region_size.height);

		if (source)
		{
			source->pop_layout(cmd);
		}

		vk::insert_global_memory_barrier(cmd,
			VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);

		return m_depth.get();
	}
}
