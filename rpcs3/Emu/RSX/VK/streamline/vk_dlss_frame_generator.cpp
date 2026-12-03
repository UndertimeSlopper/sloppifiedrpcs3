#include "stdafx.h"
#include "vk_dlss_frame_generator.h"

#include "Emu/RSX/Streamline/sl_components.h"

#ifndef HAVE_NVIDIA_STREAMLINE

namespace vk
{
	struct dlss_frame_generator::impl {};

	dlss_frame_generator::dlss_frame_generator(streamline_runtime&, const physical_device&) {}
	dlss_frame_generator::~dlss_frame_generator() = default;
	bool dlss_frame_generator::wanted() const { return false; }
	bool dlss_frame_generator::swapchain_matches() const { return true; }
	void dlss_frame_generator::before_swapchain_change(swapchain_base&) {}
	void dlss_frame_generator::after_swapchain_change(u32, const size2u&, VkFormat, bool) {}
	bool dlss_frame_generator::ui_wanted(bool) const { return false; }
	void dlss_frame_generator::capture_hudless(const vk::command_buffer&, VkImage, VkImageLayout) {}
	vk::viewable_image* dlss_frame_generator::prepare_ui(const vk::command_buffer&) { return nullptr; }
	void dlss_frame_generator::before_present(const vk::command_buffer&, bool, const size2u&, const areai&) {}
}

#else

#include "vk_sl_util.h"
#include "vk_streamline.h"

#include "../VKFramebuffer.h"
#include "../VKHelpers.h"
#include "../VKResourceManager.h"
#include "../vkutils/device.h"
#include "../vkutils/image_helpers.h"
#include "../vkutils/swapchain_core.h"

#include "Emu/RSX/Streamline/sl_probe.h"
#include "Emu/system_config.h"

LOG_CHANNEL(sl_log, "NVIDIA");

namespace vk
{
	namespace
	{
		constexpr u32 frames_between_state_reads = 300;
		constexpr u32 failures_before_giving_up = 3;

		// 2x to 6x from the setting, 0 for off
		u32 configured_multiplier()
		{
			const ::dlss_frame_generation mode = g_cfg.video.vk.dlss.frame_generation.get();
			return mode == ::dlss_frame_generation::off ? 0 : static_cast<u32>(mode) + 1;
		}

		bool same_options(const sl::DLSSGOptions& a, const sl::DLSSGOptions& b)
		{
			return a.mode == b.mode && a.numFramesToGenerate == b.numFramesToGenerate && a.flags == b.flags &&
				a.numBackBuffers == b.numBackBuffers && a.mvecDepthWidth == b.mvecDepthWidth && a.mvecDepthHeight == b.mvecDepthHeight &&
				a.colorWidth == b.colorWidth && a.colorHeight == b.colorHeight && a.colorBufferFormat == b.colorBufferFormat &&
				a.mvecBufferFormat == b.mvecBufferFormat && a.depthBufferFormat == b.depthBufferFormat &&
				a.hudLessBufferFormat == b.hudLessBufferFormat && a.uiBufferFormat == b.uiBufferFormat &&
				a.enableUserInterfaceRecomposition == b.enableUserInterfaceRecomposition;
		}

		std::string status_text(sl::DLSSGStatus status)
		{
			std::string out;
			const auto add = [&](sl::DLSSGStatus bit, std::string_view text)
			{
				if (static_cast<u32>(status) & static_cast<u32>(bit))
				{
					if (!out.empty()) out += ", ";
					out += text;
				}
			};

			add(sl::DLSSGStatus::eFailResolutionTooLow, "window too small");
			add(sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime, "Reflex not detected");
			add(sl::DLSSGStatus::eFailHDRFormatNotSupported, "HDR format not supported");
			add(sl::DLSSGStatus::eFailCommonConstantsInvalid, "invalid constants");
			add(sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled, "back buffer index not queried");
			return out.empty() ? fmt::format("status 0x%x", static_cast<u32>(status)) : out;
		}
	}

	struct dlss_frame_generator::impl
	{
		streamline_runtime& runtime;
		const sl::ViewportHandle viewport{ 0u };

		PFun_slDLSSGSetOptions* set_options = nullptr;
		PFun_slDLSSGGetState* get_state = nullptr;

		std::string adapter_name;
		u32 driver_version = 0;

		// Swapchain
		bool built_for = false;     // wanted() when the swapchain was built
		bool swapchain_ok = false;
		u32 image_count = 0;
		size2u swapchain_size{};
		VkFormat swapchain_format = VK_FORMAT_UNDEFINED;

		// RPCS3's overlays (DESIGN.md D32): the presented image without them, and them alone
		bool ui_supported = false;
		std::unique_ptr<vk::viewable_image> hudless;
		std::unique_ptr<vk::viewable_image> ui;
		u64 hudless_frame = umax;   // runtime frame serial of the last capture
		u64 ui_frame = umax;

		// Options and state
		sl::DLSSGOptions options{};
		bool options_valid = false;
		bool ever_on = false;
		size2u last_input{};
		u32 max_generated = 0;      // DLSSGState::numFramesToGenerateMax once read
		u32 recorded_limit = 0;
		u32 min_size = 0;           // DLSSGState::minWidthOrHeight once read
		sl::DLSSGStatus last_status = sl::DLSSGStatus::eOk;
		u32 frames_until_state = 0;
		u32 active_multiplier = 0;  // last logged
		bool size_warned = false;

		u32 failures = 0;
		bool failed = false;

		impl(streamline_runtime& runtime, const physical_device& gpu)
			: runtime(runtime)
		{
			VkPhysicalDeviceProperties props{};
			vkGetPhysicalDeviceProperties(static_cast<VkPhysicalDevice>(gpu), &props);
			adapter_name = props.deviceName;
			driver_version = props.driverVersion;

			if (const nvidia_sl::library* lib = runtime.library())
			{
				set_options = lib->feature_function<PFun_slDLSSGSetOptions>(sl::kFeatureDLSS_G, "slDLSSGSetOptions");
				get_state = lib->feature_function<PFun_slDLSSGGetState>(sl::kFeatureDLSS_G, "slDLSSGGetState");
			}

			if (!set_options || !get_state)
			{
				sl_log.error("DLSS Frame Generation functions are missing; frame generation is off");
				failed = true;
			}
		}

		bool wanted() const
		{
			return !failed && runtime.frame_generation_active() && configured_multiplier() != 0;
		}

		void fail(std::string_view what, sl::Result r)
		{
			if (++failures >= failures_before_giving_up)
			{
				sl_log.error("%s failed: %s. DLSS Frame Generation is off for this session", what, nvidia_sl::result_name(r));
				failed = true;
			}
			else
			{
				sl_log.warning("%s failed: %s", what, nvidia_sl::result_name(r));
			}
		}

		bool apply(const sl::DLSSGOptions& o)
		{
			if (options_valid && same_options(o, options))
			{
				return true;
			}

			if (const sl::Result r = set_options(viewport, o); r != sl::Result::eOk)
			{
				options_valid = false;
				fail("slDLSSGSetOptions", r);
				return false;
			}

			options = o;
			options_valid = true;
			ever_on |= o.mode != sl::DLSSGMode::eOff;
			frames_until_state = 0;
			return true;
		}

		std::unique_ptr<vk::viewable_image> make_image(VkImageUsageFlags usage)
		{
			const auto pdev = vk::get_current_renderer();
			auto image = std::make_unique<vk::viewable_image>(
				*pdev,
				pdev->get_memory_mapping().device_local,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				VK_IMAGE_TYPE_2D,
				swapchain_format,
				swapchain_size.width, swapchain_size.height, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
				VK_IMAGE_LAYOUT_UNDEFINED,
				VK_IMAGE_TILING_OPTIMAL,
				usage,
				VK_IMAGE_CREATE_ALLOW_NULL_RPCS3,
				VMM_ALLOCATION_POOL_SWAPCHAIN,
				RSX_FORMAT_CLASS_COLOR);

			if (!image->value)
			{
				return {};
			}
			return image;
		}

		bool ensure_ui_images()
		{
			if (!ui_supported)
			{
				return false;
			}

			if (!hudless)
			{
				hudless = make_image(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
			}
			if (!ui)
			{
				ui = make_image(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
			}

			if (!hudless || !ui)
			{
				sl_log.error("Could not allocate the DLSS Frame Generation overlay images (%ux%u); overlays are interpolated with the game",
					swapchain_size.width, swapchain_size.height);
				release_ui_images();
				ui_supported = false;
				options_valid = false; // the recomposition option changes
				return false;
			}

			return true;
		}

		void release_ui_images()
		{
			if (ui)
			{
				vk::remove_framebuffers_with_image(ui.get());
				vk::get_resource_manager()->dispose(ui);
			}
			if (hudless)
			{
				vk::get_resource_manager()->dispose(hudless);
			}
			hudless_frame = ui_frame = umax;
		}

		void read_state()
		{
			sl::DLSSGState state{};
			if (const sl::Result r = get_state(viewport, state, nullptr); r != sl::Result::eOk)
			{
				sl_log.trace("slDLSSGGetState failed: %s", nvidia_sl::result_name(r));
				return;
			}

			min_size = state.minWidthOrHeight;

			if (state.numFramesToGenerateMax && state.numFramesToGenerateMax != max_generated)
			{
				max_generated = state.numFramesToGenerateMax;
				sl_log.notice("DLSS Frame Generation: this GPU generates up to %ux", max_generated + 1);
			}

			// The settings dialog offers multipliers up to this (DESIGN.md D25)
			if (max_generated && recorded_limit != max_generated + 1)
			{
				recorded_limit = max_generated + 1;
				nvidia_sl::record_frame_generation_limit(adapter_name, driver_version, recorded_limit);
			}

			if (state.status != last_status)
			{
				last_status = state.status;
				if (state.status == sl::DLSSGStatus::eOk)
				{
					sl_log.notice("DLSS Frame Generation status: ok");
				}
				else
				{
					sl_log.warning("DLSS Frame Generation status: %s", status_text(state.status));
				}
			}
		}

		void before_present(const vk::command_buffer& cmd, bool inputs_ready, const size2u& input_size, const areai& game_area)
		{
			if (!built_for || !swapchain_ok || failed)
			{
				return;
			}

			if (!frames_until_state--)
			{
				read_state();
				frames_until_state = frames_between_state_reads;
			}

			// The game area inside the swapchain image
			const s32 x1 = std::clamp(std::min(game_area.x1, game_area.x2), 0, static_cast<s32>(swapchain_size.width));
			const s32 x2 = std::clamp(std::max(game_area.x1, game_area.x2), 0, static_cast<s32>(swapchain_size.width));
			const s32 y1 = std::clamp(std::min(game_area.y1, game_area.y2), 0, static_cast<s32>(swapchain_size.height));
			const s32 y2 = std::clamp(std::max(game_area.y1, game_area.y2), 0, static_cast<s32>(swapchain_size.height));

			if (input_size.width && input_size.height)
			{
				last_input = input_size;
			}

			const bool large_enough = !min_size || std::min(swapchain_size.width, swapchain_size.height) >= min_size;
			if (!large_enough && !size_warned)
			{
				sl_log.warning("DLSS Frame Generation needs a window of at least %u pixels on each side", min_size);
				size_warned = true;
			}

			// Frames without inputs, an empty game area or a too small window are shown as they are; DLSS-G keeps its
			// resources meanwhile (DESIGN.md D31)
			const u32 multiplier = configured_multiplier();
			const u64 serial = runtime.frame_serial();
			const bool ui_ready = ui_supported && hudless && ui && hudless_frame == serial && ui_frame == serial;
			const bool on = wanted() && multiplier && inputs_ready && x2 > x1 && y2 > y1 && large_enough && last_input.width &&
				(!ui_supported || ui_ready);

			u32 generated = std::max<u32>(multiplier, 2) - 1;
			if (max_generated)
			{
				generated = std::min(generated, max_generated);
			}

			sl::DLSSGOptions o{};
			o.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
			o.numFramesToGenerate = generated;
			o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
			if (ui_supported)
			{
				// Needs the UI colour and alpha buffer; pauses generation over full-screen menus
				o.flags = o.flags | sl::DLSSGFlags::eEnableFullscreenMenuDetection;
				o.enableUserInterfaceRecomposition = sl::Boolean::eTrue;
				o.hudLessBufferFormat = static_cast<u32>(swapchain_format);
				o.uiBufferFormat = static_cast<u32>(swapchain_format);
			}
			o.numBackBuffers = image_count;
			o.mvecDepthWidth = last_input.width;
			o.mvecDepthHeight = last_input.height;
			o.colorWidth = swapchain_size.width;
			o.colorHeight = swapchain_size.height;
			o.colorBufferFormat = static_cast<u32>(swapchain_format);
			o.mvecBufferFormat = static_cast<u32>(VK_FORMAT_R16G16_SFLOAT);
			o.depthBufferFormat = static_cast<u32>(VK_FORMAT_R32_SFLOAT);

			if (!apply(o))
			{
				return;
			}

			const u32 shown = on ? generated + 1 : 0;
			if (shown != active_multiplier)
			{
				active_multiplier = shown;
				if (shown)
				{
					sl_log.notice("DLSS Frame Generation on: %ux (%ux%u inputs, %ux%u window)", shown, last_input.width, last_input.height,
						swapchain_size.width, swapchain_size.height);
				}
				else
				{
					sl_log.notice("DLSS Frame Generation paused");
				}
			}

			if (!on)
			{
				return;
			}

			// The presented image itself is found by Streamline's present hook; only the game area is tagged
			const nvidia_sl::library* lib = runtime.library();
			sl::FrameToken* token = runtime.frame_token();
			if (!lib || !token)
			{
				return;
			}

			const sl::Extent extent = sl_util::extent(x1, y1, x2 - x1, y2 - y1);

			// The overlay images match the presented image and share its extent. Both are rewritten only by the next
			// frame, on this queue.
			sl::Resource hudless_res{};
			sl::Resource ui_res{};
			std::vector<sl::ResourceTag> tags;
			tags.emplace_back(nullptr, sl::kBufferTypeBackbuffer, sl::eValidUntilPresent, &extent);

			if (ui_ready)
			{
				hudless->change_layout(cmd, VK_IMAGE_LAYOUT_GENERAL);
				ui->change_layout(cmd, VK_IMAGE_LAYOUT_GENERAL);
				sl_util::full_barrier(cmd);

				hudless_res = sl_util::make_resource(hudless.get(), sl_util::color_view(hudless.get()), VK_IMAGE_LAYOUT_GENERAL);
				ui_res = sl_util::make_resource(ui.get(), sl_util::color_view(ui.get()), VK_IMAGE_LAYOUT_GENERAL);
				tags.emplace_back(&hudless_res, sl::kBufferTypeHUDLessColor, sl::eValidUntilPresent, &extent);
				tags.emplace_back(&ui_res, sl::kBufferTypeUIColorAndAlpha, sl::eValidUntilPresent, &extent);
			}

			if (const sl::Result r = lib->api().set_tag_for_frame(*token, viewport, tags.data(), ::size32(tags), sl_util::command_buffer(cmd)); r != sl::Result::eOk)
			{
				fail("Tagging the presented image", r);
				return;
			}

			failures = 0;
		}

		void suspend()
		{
			if (options_valid && options.mode != sl::DLSSGMode::eOff)
			{
				sl::DLSSGOptions o = options;
				o.mode = sl::DLSSGMode::eOff;
				apply(o);
				active_multiplier = 0;
			}
		}

		void free()
		{
			if (!ever_on)
			{
				return;
			}

			if (const nvidia_sl::library* lib = runtime.library())
			{
				// Long-term off: DLSS-G memory goes back (submitted frames may still use it)
				vk::get_current_renderer()->wait_idle();
				lib->api().free_resources(sl::kFeatureDLSS_G, viewport);
			}

			ever_on = false;
			options_valid = false;
		}

		void capture_hudless(const vk::command_buffer& cmd, VkImage swapchain_image, VkImageLayout layout)
		{
			if (!ensure_ui_images())
			{
				return;
			}

			const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			vk::change_image_layout(cmd, swapchain_image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, range);
			hudless->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

			VkImageCopy region{};
			region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			region.extent = { swapchain_size.width, swapchain_size.height, 1 };
			vkCmdCopyImage(cmd, swapchain_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hudless->value, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

			vk::change_image_layout(cmd, swapchain_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, range);
			hudless_frame = runtime.frame_serial();
		}

		vk::viewable_image* prepare_ui(const vk::command_buffer& cmd)
		{
			if (!ensure_ui_images())
			{
				return nullptr;
			}

			const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			const VkClearColorValue transparent{};
			ui->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			vkCmdClearColorImage(cmd, ui->value, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &transparent, 1, &range);
			ui->change_layout(cmd, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

			ui_frame = runtime.frame_serial();
			return ui.get();
		}
	};

	dlss_frame_generator::dlss_frame_generator(streamline_runtime& runtime, const physical_device& gpu)
		: m(std::make_unique<impl>(runtime, gpu))
	{
	}

	dlss_frame_generator::~dlss_frame_generator()
	{
		m->suspend();
		m->free();
		m->release_ui_images();
		m->runtime.set_low_latency(false);
	}

	bool dlss_frame_generator::wanted() const
	{
		return m->wanted();
	}

	bool dlss_frame_generator::swapchain_matches() const
	{
		return m->wanted() == m->built_for;
	}

	void dlss_frame_generator::before_swapchain_change(swapchain_base& swapchain)
	{
		// DLSS-G goes off before any window change and is switched on again by the next frame
		m->suspend();
		m->swapchain_ok = false;
		m->built_for = m->wanted();

		// Vulkan DLSS-G does not support vsync (DESIGN.md D31); the overlay capture copies the images (D32)
		swapchain.set_frame_generation_mode(m->built_for);
	}

	void dlss_frame_generator::after_swapchain_change(u32 image_count, const size2u& size, VkFormat format, bool images_readable)
	{
		if (size.width != m->swapchain_size.width || size.height != m->swapchain_size.height || format != m->swapchain_format)
		{
			m->release_ui_images();
		}

		m->image_count = image_count;
		m->swapchain_size = size;
		m->swapchain_format = format;
		m->swapchain_ok = true;
		m->size_warned = false;

		const bool ui_supported = m->built_for && images_readable;
		if (m->built_for && !images_readable)
		{
			sl_log.warning("The window's images cannot be copied; RPCS3's overlays are interpolated with the game");
		}
		if (ui_supported != m->ui_supported)
		{
			m->ui_supported = ui_supported;
			m->options_valid = false;
		}
		if (!ui_supported)
		{
			m->release_ui_images();
		}

		if (!m->built_for)
		{
			// Switched off in the settings
			m->free();
		}

		// Reflex low latency follows the setting, not the frames DLSS-G skips
		m->runtime.set_low_latency(m->built_for);
	}

	void dlss_frame_generator::before_present(const vk::command_buffer& cmd, bool inputs_ready, const size2u& input_size, const areai& game_area)
	{
		m->before_present(cmd, inputs_ready, input_size, game_area);
	}

	bool dlss_frame_generator::ui_wanted(bool inputs_ready) const
	{
		return inputs_ready && m->ui_supported && m->built_for && m->swapchain_ok && !m->failed && m->wanted();
	}

	void dlss_frame_generator::capture_hudless(const vk::command_buffer& cmd, VkImage swapchain_image, VkImageLayout layout)
	{
		m->capture_hudless(cmd, swapchain_image, layout);
	}

	vk::viewable_image* dlss_frame_generator::prepare_ui(const vk::command_buffer& cmd)
	{
		return m->prepare_ui(cmd);
	}
}

#endif
