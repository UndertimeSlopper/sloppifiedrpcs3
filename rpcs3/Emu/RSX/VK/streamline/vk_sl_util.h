#pragma once

// Helpers shared by the Streamline passes. Include only where HAVE_NVIDIA_STREAMLINE is set.

#include "Emu/RSX/Streamline/sl_loader.h"

#include "../vkutils/barriers.h"
#include "../vkutils/commands.h"
#include "../vkutils/image.h"

namespace vk::sl_util
{
	// Vulkan cannot describe an image from its handle, so Streamline gets the description with every tag
	inline sl::Resource make_resource(vk::viewable_image* image, const vk::image_view* view, VkImageLayout layout)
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

	inline const vk::image_view* color_view(vk::viewable_image* image)
	{
		return image->get_view(rsx::default_remap_vector.with_encoding(VK_REMAP_IDENTITY), VK_IMAGE_ASPECT_COLOR_BIT);
	}

	// RPCS3 does not know which stages Streamline uses
	inline void full_barrier(const vk::command_buffer& cmd)
	{
		vk::insert_global_memory_barrier(cmd);
	}

	inline sl::Extent extent(u32 left, u32 top, u32 width, u32 height)
	{
		sl::Extent e{};
		e.left = left;
		e.top = top;
		e.width = width;
		e.height = height;
		return e;
	}

	inline sl::CommandBuffer* command_buffer(const vk::command_buffer& cmd)
	{
		return static_cast<VkCommandBuffer>(cmd);
	}
}
