// Regression test for the DLSS motion vector shaders (DESIGN.md D27). Not part of the build.
//
// Renders synthetic frame sequences (textured background, a moving object, a static HUD), runs the shader chain
// with the parameters vk_dlss_inputs.cpp uses, and checks the vectors against the known motion. Any Vulkan
// device works, including Mesa's software rasterizer:
//
//   rpcs3/Emu/RSX/VK/streamline/tests/run_motion_estimation_test.sh
//
// The plan, the push constant blocks and the tuning constants below mirror vk_dlss_inputs.cpp; keep them in step.
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::printf("%s failed %d at line %d\n", #x, r_, __LINE__); std::exit(2); } } while (0)

using u32 = uint32_t;

static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static VkDescriptorPool dpool;
static VkSampler sampler;
static VkPhysicalDeviceMemoryProperties memprops;

static u32 find_mem(u32 bits, VkMemoryPropertyFlags f)
{
	for (u32 i = 0; i < memprops.memoryTypeCount; i++)
		if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & f) == f) return i;
	std::printf("no memory type\n");
	std::exit(2);
}

struct Image { VkImage img{}; VkDeviceMemory mem{}; VkImageView view{}; u32 w = 0, h = 0; VkFormat fmt{}; };
struct Buffer { VkBuffer buf{}; VkDeviceMemory mem{}; void* map = nullptr; VkDeviceSize size = 0; };

static VkCommandBuffer begin()
{
	VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	ai.commandPool = pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
	VkCommandBuffer cmd; CHECK(vkAllocateCommandBuffers(dev, &ai, &cmd));
	VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	CHECK(vkBeginCommandBuffer(cmd, &bi));
	return cmd;
}

static void submit(VkCommandBuffer cmd)
{
	CHECK(vkEndCommandBuffer(cmd));
	VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
	si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
	CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
	CHECK(vkQueueWaitIdle(queue));
	vkFreeCommandBuffers(dev, pool, 1, &cmd);
}

static void barrier(VkCommandBuffer cmd)
{
	VkMemoryBarrier b{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
	b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
}

static Image make_image(u32 w, u32 h, VkFormat fmt)
{
	Image im; im.w = w; im.h = h; im.fmt = fmt;
	VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = { w, h, 1 }; ci.mipLevels = 1; ci.arrayLayers = 1;
	ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
	ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	CHECK(vkCreateImage(dev, &ci, nullptr, &im.img));
	VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, im.img, &mr);
	VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	ai.allocationSize = mr.size; ai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	CHECK(vkAllocateMemory(dev, &ai, nullptr, &im.mem));
	CHECK(vkBindImageMemory(dev, im.img, im.mem, 0));
	VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	vi.image = im.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt; vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	CHECK(vkCreateImageView(dev, &vi, nullptr, &im.view));

	VkCommandBuffer cmd = begin();
	VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL; b.image = im.img;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
	submit(cmd);
	return im;
}

static Buffer make_buffer(VkDeviceSize size)
{
	Buffer b; b.size = size;
	VkBufferCreateInfo ci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	ci.size = size; ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	CHECK(vkCreateBuffer(dev, &ci, nullptr, &b.buf));
	VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b.buf, &mr);
	VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	ai.allocationSize = mr.size; ai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	CHECK(vkAllocateMemory(dev, &ai, nullptr, &b.mem));
	CHECK(vkBindBufferMemory(dev, b.buf, b.mem, 0));
	CHECK(vkMapMemory(dev, b.mem, 0, size, 0, &b.map));
	return b;
}

static void upload(Image& im, const void* data, size_t bytes)
{
	Buffer b = make_buffer(bytes);
	std::memcpy(b.map, data, bytes);
	VkCommandBuffer cmd = begin();
	VkBufferImageCopy r{}; r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; r.imageExtent = { im.w, im.h, 1 };
	vkCmdCopyBufferToImage(cmd, b.buf, im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
	submit(cmd);
}

static std::vector<uint16_t> download_rg16f(Image& im)
{
	Buffer b = make_buffer(size_t(im.w) * im.h * 4);
	VkCommandBuffer cmd = begin();
	barrier(cmd);
	VkBufferImageCopy r{}; r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; r.imageExtent = { im.w, im.h, 1 };
	vkCmdCopyImageToBuffer(cmd, im.img, VK_IMAGE_LAYOUT_GENERAL, b.buf, 1, &r);
	submit(cmd);
	std::vector<uint16_t> out(size_t(im.w) * im.h * 2);
	std::memcpy(out.data(), b.map, out.size() * 2);
	return out;
}

static float half_to_float(uint16_t h)
{
	const u32 s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
	float v;
	if (e == 0) v = std::ldexp(float(m), -24);
	else if (e == 31) v = m ? NAN : INFINITY;
	else v = std::ldexp(float(m + 1024), int(e) - 25);
	return s ? -v : v;
}

struct Pass
{
	VkDescriptorSetLayout dsl{}; VkPipelineLayout pl{}; VkPipeline pipe{};
	std::vector<VkDescriptorType> types; u32 pc = 0;
};

static Pass make_pass(const std::string& spv, std::vector<VkDescriptorType> types, u32 pc)
{
	Pass p; p.types = types; p.pc = pc;
	std::ifstream f(spv, std::ios::binary);
	std::vector<char> code((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
	VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	smi.codeSize = code.size(); smi.pCode = reinterpret_cast<const u32*>(code.data());
	VkShaderModule sm; CHECK(vkCreateShaderModule(dev, &smi, nullptr, &sm));

	std::vector<VkDescriptorSetLayoutBinding> b;
	for (u32 i = 0; i < types.size(); i++) b.push_back({ i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr });
	VkDescriptorSetLayoutCreateInfo dli{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	dli.bindingCount = u32(b.size()); dli.pBindings = b.data();
	CHECK(vkCreateDescriptorSetLayout(dev, &dli, nullptr, &p.dsl));
	VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, pc };
	VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	pli.setLayoutCount = 1; pli.pSetLayouts = &p.dsl; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
	CHECK(vkCreatePipelineLayout(dev, &pli, nullptr, &p.pl));
	VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
	ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr };
	ci.layout = p.pl;
	CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p.pipe));
	return p;
}

static void dispatch(VkCommandBuffer cmd, Pass& p, std::vector<Image*> imgs, const void* pc, u32 w, u32 h)
{
	VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	ai.descriptorPool = dpool; ai.descriptorSetCount = 1; ai.pSetLayouts = &p.dsl;
	VkDescriptorSet set; CHECK(vkAllocateDescriptorSets(dev, &ai, &set));
	std::vector<VkDescriptorImageInfo> infos(imgs.size());
	std::vector<VkWriteDescriptorSet> writes(imgs.size());
	for (u32 i = 0; i < imgs.size(); i++)
	{
		infos[i] = { sampler, imgs[i]->view, VK_IMAGE_LAYOUT_GENERAL };
		writes[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		writes[i].dstSet = set; writes[i].dstBinding = i; writes[i].descriptorCount = 1; writes[i].descriptorType = p.types[i];
		writes[i].pImageInfo = &infos[i];
	}
	vkUpdateDescriptorSets(dev, u32(writes.size()), writes.data(), 0, nullptr);
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipe);
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pl, 0, 1, &set, 0, nullptr);
	vkCmdPushConstants(cmd, p.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, p.pc, pc);
	vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
	barrier(cmd);
}

// ---- Synthetic content ----
static float hash2(int x, int y, int seed)
{
	u32 h = u32(x) * 374761393u + u32(y) * 668265263u + u32(seed) * 2246822519u;
	h = (h ^ (h >> 13)) * 1274126177u;
	return float((h ^ (h >> 16)) & 0xffff) / 65535.f;
}

static float vnoise(float x, float y, int seed)
{
	const int xi = int(std::floor(x)), yi = int(std::floor(y));
	float tx = x - xi, ty = y - yi;
	tx = tx * tx * (3 - 2 * tx); ty = ty * ty * (3 - 2 * ty);
	const float a = hash2(xi, yi, seed), b = hash2(xi + 1, yi, seed), c = hash2(xi, yi + 1, seed), d = hash2(xi + 1, yi + 1, seed);
	return (a * (1 - tx) + b * tx) * (1 - ty) + (c * (1 - tx) + d * tx) * ty;
}

static float texture_fn(float x, float y, int seed)
{
	return 0.5f * vnoise(x / 32.f, y / 32.f, seed) + 0.3f * vnoise(x / 8.f, y / 8.f, seed + 1) + 0.2f * vnoise(x / 3.f, y / 3.f, seed + 2);
}

struct Scene
{
	float bgx, bgy;          // background velocity (content moves by this per frame)
	float obx, oby;          // object velocity
	float fade = 0.f;        // brightness change per frame
};

static const u32 W = 1280, H = 720;
static const int OBJ_X = 500, OBJ_Y = 250, OBJ_W = 300, OBJ_H = 200; // object rectangle at frame 0
static const int HUD_X = 40, HUD_Y = 30, HUD_W = 240, HUD_H = 70;

enum region_t { R_BG, R_OBJ, R_HUD, R_EDGE };

static region_t classify(int x, int y, const Scene& s, int frame)
{
	if (x >= HUD_X && x < HUD_X + HUD_W && y >= HUD_Y && y < HUD_Y + HUD_H) return R_HUD;
	const float ox = OBJ_X + s.obx * frame, oy = OBJ_Y + s.oby * frame;
	const int m = 10;
	const bool inner = x >= ox + m && x < ox + OBJ_W - m && y >= oy + m && y < oy + OBJ_H - m;
	const bool outer = x >= ox - m && x < ox + OBJ_W + m && y >= oy - m && y < oy + OBJ_H + m;
	if (inner) return R_OBJ;
	if (outer) return R_EDGE;
	return R_BG;
}

static std::vector<uint8_t> render(const Scene& s, int frame)
{
	std::vector<uint8_t> px(size_t(W) * H * 4);
	for (u32 y = 0; y < H; y++)
		for (u32 x = 0; x < W; x++)
		{
			const float fx = x + 0.5f, fy = y + 0.5f;
			float v;
			if (fx >= HUD_X && fx < HUD_X + HUD_W && fy >= HUD_Y && fy < HUD_Y + HUD_H)
				v = 0.2f + 0.6f * texture_fn(fx, fy, 99);
			else
			{
				const float ox = OBJ_X + s.obx * frame, oy = OBJ_Y + s.oby * frame;
				if (fx >= ox && fx < ox + OBJ_W && fy >= oy && fy < oy + OBJ_H)
					v = texture_fn(fx - s.obx * frame, fy - s.oby * frame, 7);
				else
					v = 0.8f * texture_fn(fx - s.bgx * frame, fy - s.bgy * frame, 3);
				v = std::clamp(v + s.fade * frame, 0.f, 1.f);
			}
			const uint8_t c = uint8_t(std::lround(v * 255));
			uint8_t* p = &px[(size_t(y) * W + x) * 4];
			p[0] = c; p[1] = uint8_t(std::lround(v * 200)); p[2] = uint8_t(255 - c); p[3] = 255;
		}
	return px;
}

// ---- Estimator, mirroring vk_dlss_inputs.cpp ----
struct ReducePC { float origin[2]; float footprint[2]; float inv_source[2]; int dest[2]; };
struct SearchPC { int size[2]; int guide_size[2]; float guide_scale[2]; int radius; int flags; float lambda; float zero_bias; };
struct MedianPC { int size[2]; };
struct UpPC { int origin[2]; int size[2]; int flow_size[2]; float flow_to_pixels[2]; float range_weight; int zero_vectors; };

constexpr u32 max_working_size = 960;
constexpr u32 max_levels = 5;
constexpr u32 min_coarse_size = 32;
constexpr int coarse_radius = 4;
constexpr float distance_lambda = 0.02f;
constexpr float zero_bias = 0.05f;
constexpr float range_weight = 50.f;

struct Limits
{
	float background_epe, object_epe, hud_epe, object_bad_percent;
};

struct Case
{
	const char* name;
	Scene scene;
	Limits limits;
};

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		std::printf("usage: %s <directory with me_*.spv>\n", argv[0]);
		return 2;
	}
	const std::string dir = argv[1];

	VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO }; app.apiVersion = VK_API_VERSION_1_1;
	VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO }; ici.pApplicationInfo = &app;
	CHECK(vkCreateInstance(&ici, nullptr, &inst));
	u32 n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd);
	if (!n) { std::printf("no Vulkan device\n"); return 2; }
	VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
	std::printf("device: %s\n", props.deviceName);
	vkGetPhysicalDeviceMemoryProperties(pd, &memprops);
	VkPhysicalDeviceFeatures feats{}; feats.shaderStorageImageExtendedFormats = VK_TRUE;
	float prio = 1.f;
	VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO }; qci.queueFamilyIndex = 0; qci.queueCount = 1; qci.pQueuePriorities = &prio;
	VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO }; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci; dci.pEnabledFeatures = &feats;
	CHECK(vkCreateDevice(pd, &dci, nullptr, &dev));
	vkGetDeviceQueue(dev, 0, 0, &queue);
	VkCommandPoolCreateInfo cpi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO }; cpi.queueFamilyIndex = 0; cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	CHECK(vkCreateCommandPool(dev, &cpi, nullptr, &pool));
	VkDescriptorPoolSize ps[] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4000 }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2000 } };
	VkDescriptorPoolCreateInfo dpi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; dpi.maxSets = 2000; dpi.poolSizeCount = 2; dpi.pPoolSizes = ps;
	CHECK(vkCreateDescriptorPool(dev, &dpi, nullptr, &dpool));
	VkSamplerCreateInfo sci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	sci.magFilter = sci.minFilter = VK_FILTER_LINEAR; sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; sci.maxLod = 1.f;
	CHECK(vkCreateSampler(dev, &sci, nullptr, &sampler));

	const auto S = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, I = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	Pass luma = make_pass(dir + "/me_LUMA.spv", { S, I }, sizeof(ReducePC));
	Pass reduce = make_pass(dir + "/me_REDUCE.spv", { S, I }, sizeof(ReducePC));
	Pass search = make_pass(dir + "/me_SEARCH.spv", { S, S, S, I }, sizeof(SearchPC));
	Pass median = make_pass(dir + "/me_MEDIAN.spv", { S, I }, sizeof(MedianPC));
	Pass upsample = make_pass(dir + "/me_UPSAMPLE.spv", { S, S, S, I }, sizeof(UpPC));

	// motion_estimator::plan
	const u32 factor = std::max(1u, (std::max(W, H) + max_working_size - 1) / max_working_size);
	std::vector<std::array<u32, 2>> sizes{ { (W + factor - 1) / factor, (H + factor - 1) / factor } };
	while (sizes.size() < max_levels && std::min(sizes.back()[0], sizes.back()[1]) >= min_coarse_size)
		sizes.push_back({ (sizes.back()[0] + 1) / 2, (sizes.back()[1] + 1) / 2 });
	const size_t levels = sizes.size();
	std::printf("levels:");
	for (auto& s : sizes) std::printf(" %ux%u", s[0], s[1]);
	std::printf("\n");

	Image color = make_image(W, H, VK_FORMAT_R8G8B8A8_UNORM);
	std::vector<Image> pyr[2], flow, scratch;
	for (int k = 0; k < 2; k++) for (auto& s : sizes) pyr[k].push_back(make_image(s[0], s[1], VK_FORMAT_R32_SFLOAT));
	for (auto& s : sizes) flow.push_back(make_image(s[0], s[1], VK_FORMAT_R16G16B16A16_SFLOAT));
	for (auto& s : sizes) scratch.push_back(make_image(s[0], s[1], VK_FORMAT_R16G16B16A16_SFLOAT));
	Image filtered[2] = { make_image(sizes[0][0], sizes[0][1], VK_FORMAT_R16G16B16A16_SFLOAT), make_image(sizes[0][0], sizes[0][1], VK_FORMAT_R16G16B16A16_SFLOAT) };
	Image mv = make_image(W, H, VK_FORMAT_R16G16_SFLOAT);

	// Limits sit above the measured errors with some margin; the object limits matter most. Fast motion leaves
	// errors along object edges and around the HUD (newly revealed or ambiguous blocks).
	const Case cases[] = {
		{ "pan and object", { 3.25f, -1.5f, -14.f, 6.5f }, { 0.4f, 0.3f, 0.3f, 1.f } },
		{ "fast object", { 0.f, 0.f, 40.f, -22.f }, { 0.6f, 4.f, 0.1f, 6.f } },
		{ "fade", { -6.5f, 2.25f, 9.75f, 0.f, 0.01f }, { 0.5f, 0.3f, 0.5f, 1.f } },
		{ "static", { 0.f, 0.f, 0.f, 0.f }, { 0.f, 0.f, 0.f, 0.f } },
		{ "fast pan", { 60.f, 8.f, 60.f, 8.f }, { 9.f, 0.1f, 14.f, 1.f } },
		{ "sub-pixel drift", { 0.3f, -0.2f, 0.3f, -0.2f }, { 0.2f, 0.2f, 0.1f, 0.f } },
	};

	bool pass = true;
	for (const Case& c : cases)
	{
		const Scene& sc = c.scene;
		int cur = 0;
		bool history = false, temporal = false;
		double worst[4] = {};
		for (int frame = 0; frame < 4; frame++)
		{
			auto px = render(sc, frame);
			upload(color, px.data(), px.size());

			VkCommandBuffer cmd = begin();
			ReducePC lp{ { 0.f, 0.f }, { float(W) / sizes[0][0], float(H) / sizes[0][1] }, { 1.f / W, 1.f / H }, { int(sizes[0][0]), int(sizes[0][1]) } };
			dispatch(cmd, luma, { &color, &pyr[cur][0] }, &lp, sizes[0][0], sizes[0][1]);
			for (size_t k = 1; k < levels; k++)
			{
				ReducePC rp{ { 0.f, 0.f }, { float(sizes[k - 1][0]) / sizes[k][0], float(sizes[k - 1][1]) / sizes[k][1] }, { 1.f / sizes[k - 1][0], 1.f / sizes[k - 1][1] }, { int(sizes[k][0]), int(sizes[k][1]) } };
				dispatch(cmd, reduce, { &pyr[cur][k - 1], &pyr[cur][k] }, &rp, sizes[k][0], sizes[k][1]);
			}

			if (history)
			{
				for (size_t k = levels; k-- > 0;)
				{
					SearchPC sp{};
					sp.size[0] = int(sizes[k][0]); sp.size[1] = int(sizes[k][1]);
					sp.lambda = distance_lambda;
					sp.zero_bias = zero_bias;
					Image* guide;
					if (k == levels - 1)
					{
						guide = &filtered[cur ^ 1];
						sp.guide_size[0] = int(sizes[0][0]); sp.guide_size[1] = int(sizes[0][1]);
						sp.guide_scale[0] = float(sizes[k][0]) / sizes[0][0]; sp.guide_scale[1] = float(sizes[k][1]) / sizes[0][1];
						sp.radius = coarse_radius;
						sp.flags = temporal ? (1 | 4) : 0;
					}
					else
					{
						guide = &flow[k + 1];
						sp.guide_size[0] = int(sizes[k + 1][0]); sp.guide_size[1] = int(sizes[k + 1][1]);
						sp.guide_scale[0] = float(sizes[k][0]) / sizes[k + 1][0]; sp.guide_scale[1] = float(sizes[k][1]) / sizes[k + 1][1];
						sp.radius = 0;
						sp.flags = 1;
					}
					dispatch(cmd, search, { &pyr[cur][k], &pyr[cur ^ 1][k], guide, &scratch[k] }, &sp, sizes[k][0], sizes[k][1]);

					SearchPC pp = sp;
					pp.guide_size[0] = sp.size[0]; pp.guide_size[1] = sp.size[1];
					pp.guide_scale[0] = pp.guide_scale[1] = 1.f;
					pp.radius = 0;
					pp.flags = 1 | (k == 0 ? 2 : 0);
					dispatch(cmd, search, { &pyr[cur][k], &pyr[cur ^ 1][k], &scratch[k], &flow[k] }, &pp, sizes[k][0], sizes[k][1]);
				}
				MedianPC mp{ { int(sizes[0][0]), int(sizes[0][1]) } };
				dispatch(cmd, median, { &flow[0], &filtered[cur] }, &mp, sizes[0][0], sizes[0][1]);
			}

			UpPC up{ { 0, 0 }, { int(W), int(H) }, { int(sizes[0][0]), int(sizes[0][1]) }, { float(W) / sizes[0][0], float(H) / sizes[0][1] }, range_weight, history ? 0 : 1 };
			dispatch(cmd, upsample, { &color, &pyr[cur][0], &filtered[cur], &mv }, &up, W, H);
			submit(cmd);
			vkResetDescriptorPool(dev, dpool, 0);

			auto out = download_rg16f(mv);
			double err[4] = {}, bad[4] = {}, cnt[4] = {};
			for (u32 y = 0; y < H; y++)
				for (u32 x = 0; x < W; x++)
				{
					const region_t r = classify(int(x), int(y), sc, frame);
					float ex = 0, ey = 0;
					if (!history) {}
					else if (r == R_BG) { ex = -sc.bgx; ey = -sc.bgy; }
					else if (r == R_OBJ) { ex = -sc.obx; ey = -sc.oby; }
					else if (r == R_EDGE) continue;
					const float mx = half_to_float(out[(size_t(y) * W + x) * 2]), my = half_to_float(out[(size_t(y) * W + x) * 2 + 1]);
					const double e = std::hypot(mx - ex, my - ey);
					err[r] += e; bad[r] += e > 1.0; cnt[r]++;
				}

			std::printf("%-16s frame %d: background EPE %.3f (%.2f%% > 1 px)  object EPE %.3f (%.2f%%)  hud EPE %.3f (%.2f%%)\n", c.name, frame,
				err[R_BG] / cnt[R_BG], 100.0 * bad[R_BG] / cnt[R_BG], err[R_OBJ] / cnt[R_OBJ], 100.0 * bad[R_OBJ] / cnt[R_OBJ],
				err[R_HUD] / cnt[R_HUD], 100.0 * bad[R_HUD] / cnt[R_HUD]);
			worst[0] = std::max(worst[0], err[R_BG] / cnt[R_BG]);
			worst[1] = std::max(worst[1], err[R_OBJ] / cnt[R_OBJ]);
			worst[2] = std::max(worst[2], err[R_HUD] / cnt[R_HUD]);
			worst[3] = std::max(worst[3], 100.0 * bad[R_OBJ] / cnt[R_OBJ]);

			temporal = history;
			history = true;
			cur ^= 1;
		}

		const bool ok = worst[0] <= c.limits.background_epe && worst[1] <= c.limits.object_epe && worst[2] <= c.limits.hud_epe && worst[3] <= c.limits.object_bad_percent;
		std::printf("%-16s %s\n", c.name, ok ? "ok" : "FAILED");
		pass = pass && ok;
	}

	std::printf("%s\n", pass ? "PASS" : "FAIL");
	return pass ? 0 : 1;
}
