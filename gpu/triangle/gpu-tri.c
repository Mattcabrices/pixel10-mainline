// SPDX-License-Identifier: MIT
/*
 * Draw one triangle into memory (never to the screen), copy it to a buffer
 * and check every pixel on the CPU. Loads the Vulkan driver directly.
 *
 * usage: gpu-tri DRIVER.so MODE SIZE ROUNDS [OUT.ppm]
 *   MODE: info   create the device, print what it offers, submit nothing
 *         copy   fill the picture by a transfer clear, copy it out
 *         clear  empty render pass with a clear color, copy it out
 *         tri    clear, then draw the triangle, copy it out
 * exit: 0 all pixels right, 1 setup error, 2 wrong pixels, 3 GPU did not finish
 */
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "tri.vert.h"
#include "tri.frag.h"

#define GUARD 64u
#define POISON 0xdeadbeefu
#define BG 0xff804020u		/* R 0x20 G 0x40 B 0x80 */
#define FG 0xff0066ffu		/* R 0xff G 0x66 B 0x00 */
#define TIMEOUT_NS 5000000000ull

#define say(...) (printf("gpu-tri: " __VA_ARGS__), putchar('\n'), fflush(stdout))
/* Leave at once: after a lost job, cleaning up would only touch the GPU again. */
#define CK(x) do { say("about to %s", #x); VkResult r_ = (x); if (r_) { \
	say("error %d in %s", r_, #x); _exit(r_ == VK_TIMEOUT || r_ == VK_ERROR_DEVICE_LOST ? 3 : 1); } } while (0)
#define I(n) PFN_vk##n n = (PFN_vk##n)gipa(inst, "vk" #n); if (!n) { say("no " #n); return 1; }
#define D(n) PFN_vk##n n = (PFN_vk##n)GetDeviceProcAddr(dev, "vk" #n); if (!n) { say("no " #n); return 1; }

static const double P[3][2] = { { -0.803, -0.707 }, { 0.853, -0.307 }, { -0.207, 0.877 } };

/* Distance in pixels from a pixel center to the nearest edge, positive inside. */
static double inside(unsigned x, unsigned y, unsigned n)
{
	double best = 1e9;

	for (int i = 0; i < 3; i++) {
		const double *a = P[i], *b = P[(i + 1) % 3];
		double ax = (a[0] + 1) * n / 2, ay = (a[1] + 1) * n / 2;
		double bx = (b[0] + 1) * n / 2, by = (b[1] + 1) * n / 2;
		double d = ((bx - ax) * (y + 0.5 - ay) - (by - ay) * (x + 0.5 - ax)) / hypot(bx - ax, by - ay);

		best = fmin(best, d);
	}
	return best;
}

static uint32_t pick(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want)
{
	for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
		if ((bits >> i & 1) && (mp->memoryTypes[i].propertyFlags & want) == want)
			return i;
	return UINT32_MAX;
}

int main(int argc, char **argv)
{
	if (argc < 5)
		return say("usage: gpu-tri DRIVER.so info|copy|clear|tri SIZE ROUNDS [OUT.ppm]"), 1;
	const char *mode = argv[2];
	unsigned n = atoi(argv[3]), rounds = atoi(argv[4]);
	int copy = !strcmp(mode, "copy"), tri = !strcmp(mode, "tri"), info = !strcmp(mode, "info");

	if ((!copy && !tri && !info && strcmp(mode, "clear")) || n < 16 || n > 2048 || !rounds)
		return say("bad argument"), 1;
	void *so = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!so)
		return say("%s", dlerror()), 1;
	PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(so, "vk_icdGetInstanceProcAddr");
	VkResult (*neg)(uint32_t *) = (VkResult (*)(uint32_t *))dlsym(so, "vk_icdNegotiateLoaderICDInterfaceVersion");
	uint32_t ver = 5;
	if (neg)
		neg(&ver);
	VkInstance inst = NULL;
	PFN_vkCreateInstance CreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
	CK(CreateInstance(&(VkInstanceCreateInfo){ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &(VkApplicationInfo){ .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
			.apiVersion = VK_API_VERSION_1_1 } }, NULL, &inst));
	I(EnumeratePhysicalDevices) I(GetPhysicalDeviceProperties) I(GetPhysicalDeviceMemoryProperties)
	I(GetPhysicalDeviceQueueFamilyProperties) I(GetPhysicalDeviceFormatProperties) I(CreateDevice)
	I(GetDeviceProcAddr) I(DestroyInstance)

	VkPhysicalDevice pd;
	uint32_t c = 1;
	VkResult r = EnumeratePhysicalDevices(inst, &c, &pd);
	if ((r && r != VK_INCOMPLETE) || !c)
		return say("no GPU (%d)", r), 1;
	VkPhysicalDeviceProperties pp;
	GetPhysicalDeviceProperties(pd, &pp);
	say("GPU %s", pp.deviceName);
	VkQueueFamilyProperties qf[8];
	c = 8;
	GetPhysicalDeviceQueueFamilyProperties(pd, &c, qf);
	uint32_t fam = UINT32_MAX;
	for (uint32_t i = 0; i < c; i++) {
		say("queue family %u flags 0x%x", i, qf[i].queueFlags);
		if (fam == UINT32_MAX && (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
			fam = i;
	}
	VkFormatProperties fp;
	GetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R8G8B8A8_UNORM, &fp);
	say("RGBA8 linear 0x%x optimal 0x%x", fp.linearTilingFeatures, fp.optimalTilingFeatures);
	if (fam == UINT32_MAX || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
		return say("driver cannot draw"), 1;
	VkPhysicalDeviceMemoryProperties mp;
	GetPhysicalDeviceMemoryProperties(pd, &mp);

	VkDevice dev;
	float prio = 1;
	CK(CreateDevice(pd, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
		.pQueueCreateInfos = &(VkDeviceQueueCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
			.queueFamilyIndex = fam, .queueCount = 1, .pQueuePriorities = &prio } }, NULL, &dev));
	D(GetDeviceQueue) D(CreateImage) D(GetImageMemoryRequirements) D(BindImageMemory) D(CreateImageView)
	D(CreateBuffer) D(GetBufferMemoryRequirements) D(BindBufferMemory) D(AllocateMemory) D(MapMemory)
	D(CreateRenderPass) D(CreateFramebuffer) D(CreateShaderModule) D(CreatePipelineLayout) D(CreateGraphicsPipelines)
	D(CreateCommandPool) D(AllocateCommandBuffers) D(BeginCommandBuffer) D(EndCommandBuffer) D(CmdBeginRenderPass)
	D(CmdEndRenderPass) D(CmdBindPipeline) D(CmdDraw) D(CmdPipelineBarrier) D(CmdCopyImageToBuffer)
	D(CmdClearColorImage) D(CreateFence) D(ResetFences) D(WaitForFences) D(QueueSubmit) D(DeviceWaitIdle)
	D(DestroyPipeline) D(DestroyPipelineLayout) D(DestroyShaderModule) D(DestroyFramebuffer) D(DestroyRenderPass)
	D(DestroyImageView) D(DestroyImage) D(DestroyBuffer) D(FreeMemory) D(DestroyFence) D(DestroyCommandPool) D(DestroyDevice)
	if (info) {
		DestroyDevice(dev, NULL);
		DestroyInstance(inst, NULL);
		return say("finished: nothing submitted"), 0;
	}
	VkQueue q;
	GetDeviceQueue(dev, fam, 0, &q);

	VkImage img;
	VkMemoryRequirements mr;
	VkDeviceMemory im, bm;
	CK(CreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
		.format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { n, n, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = 1,
		.tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
		VK_IMAGE_USAGE_TRANSFER_DST_BIT }, NULL, &img));
	GetImageMemoryRequirements(dev, img, &mr);
	uint32_t t = pick(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (t == UINT32_MAX)
		return say("no image memory"), 1;
	CK(AllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = mr.size, .memoryTypeIndex = t }, NULL, &im));
	CK(BindImageMemory(dev, img, im, 0));
	VkBuffer buf;
	uint32_t px = n * n, words = px + 2 * GUARD;
	CK(CreateBuffer(dev, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = words * 4ull,
		.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT }, NULL, &buf));
	GetBufferMemoryRequirements(dev, buf, &mr);
	t = pick(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (t == UINT32_MAX)
		return say("no buffer memory"), 1;
	CK(AllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = mr.size, .memoryTypeIndex = t }, NULL, &bm));
	CK(BindBufferMemory(dev, buf, bm, 0));
	uint32_t *map;
	CK(MapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, (void **)&map));

	VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	VkRenderPass rp = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE;
	VkFramebuffer fb = VK_NULL_HANDLE;
	VkPipelineLayout pl = VK_NULL_HANDLE;
	VkPipeline pipe = VK_NULL_HANDLE;
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	if (!copy) {
		CK(CreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
			.viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = all }, NULL, &view));
		CK(CreateRenderPass(dev, &(VkRenderPassCreateInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
			.attachmentCount = 1, .pAttachments = &(VkAttachmentDescription){ .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = 1,
				.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
				.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
				.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL },
			.subpassCount = 1, .pSubpasses = &(VkSubpassDescription){ .colorAttachmentCount = 1,
				.pColorAttachments = &(VkAttachmentReference){ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL } },
			.dependencyCount = 1, .pDependencies = &(VkSubpassDependency){ 0, VK_SUBPASS_EXTERNAL,
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0 } }, NULL, &rp));
		CK(CreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
			.renderPass = rp, .attachmentCount = 1, .pAttachments = &view, .width = n, .height = n, .layers = 1 }, NULL, &fb));
	}
	if (tri) {
		CK(CreateShaderModule(dev, &(VkShaderModuleCreateInfo){ .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
			.codeSize = sizeof(tri_vert), .pCode = tri_vert }, NULL, &vs));
		CK(CreateShaderModule(dev, &(VkShaderModuleCreateInfo){ .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
			.codeSize = sizeof(tri_frag), .pCode = tri_frag }, NULL, &fs));
		CK(CreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &pl));
		VkPipelineShaderStageCreateInfo st[2] = {
			{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
			{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
		CK(CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
			.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
			.pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO },
			.pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
				.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
			.pViewportState = &(VkPipelineViewportStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
				.viewportCount = 1, .pViewports = &(VkViewport){ 0, 0, n, n, 0, 1 },
				.scissorCount = 1, .pScissors = &(VkRect2D){ { 0, 0 }, { n, n } } },
			.pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
				.cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 },
			.pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
				.rasterizationSamples = 1 },
			.pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
				.attachmentCount = 1, .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 15 } },
			.layout = pl, .renderPass = rp }, NULL, &pipe));
	}

	VkCommandPool cp;
	VkCommandBuffer cb;
	VkFence f;
	CK(CreateCommandPool(dev, &(VkCommandPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = fam }, NULL, &cp));
	CK(AllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = cp, .commandBufferCount = 1 }, &cb));
	CK(CreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &f));
	CK(BeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
	VkClearValue bg = { .color.float32 = { 0x20 / 255.f, 0x40 / 255.f, 0x80 / 255.f, 1 } };
	if (copy) {
		VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
			.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = all };
		CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
		CmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bg.color, 1, &all);
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		b.oldLayout = b.newLayout;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
	} else {
		CmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp,
			.framebuffer = fb, .renderArea.extent = { n, n }, .clearValueCount = 1, .pClearValues = &bg }, VK_SUBPASS_CONTENTS_INLINE);
		if (tri) {
			CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
			CmdDraw(cb, 3, 1, 0, 0);
		}
		CmdEndRenderPass(cb);
	}
	CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &(VkBufferImageCopy){ .bufferOffset = GUARD * 4,
		.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { n, n, 1 } });
	CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &(VkMemoryBarrier){
		.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT }, 0, NULL, 0, NULL);
	CK(EndCommandBuffer(cb));

	unsigned bad_total = 0;
	for (unsigned k = 0; k < rounds && !bad_total; k++) {
		for (uint32_t i = 0; i < words; i++)
			map[i] = POISON;
		CK(ResetFences(dev, 1, &f));
		CK(QueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb }, f));
		CK(WaitForFences(dev, 1, &f, 1, TIMEOUT_NS));
		unsigned in = 0, edge = 0, bad = 0, guard = 0;
		for (uint32_t i = 0; i < GUARD; i++)
			guard += (map[i] != POISON) + (map[GUARD + px + i] != POISON);
		for (uint32_t i = 0; i < px; i++) {
			uint32_t v = map[GUARD + i];
			double d = tri ? inside(i % n, i / n, n) : -1e9;
			/* Within 1/100 pixel of an edge either answer is legal. */
			int ok = fabs(d) < 0.01 ? (edge++, v == FG || v == BG) : v == (d > 0 ? FG : BG);

			in += v == FG;
			if (!ok && bad++ < 8)
				say("wrong pixel %u,%u: 0x%08x, wanted 0x%08x", i % n, i / n, v, d > 0 ? FG : BG);
		}
		bad_total = bad + guard;
		if (!k || bad_total || k + 1 == rounds)
			say("round %u: %u pixels, %u triangle, %u on an edge, %u wrong, %u guard words damaged", k + 1, px, in, edge, bad, guard);
	}
	FILE *o = argc > 5 ? fopen(argv[5], "wb") : NULL;
	if (o) {
		fprintf(o, "P6 %u %u 255\n", n, n);
		for (uint32_t i = 0; i < px; i++)
			fwrite(&map[GUARD + i], 3, 1, o);
		fclose(o);
	}
	CK(DeviceWaitIdle(dev));
	DestroyFence(dev, f, NULL);
	DestroyCommandPool(dev, cp, NULL);
	DestroyPipeline(dev, pipe, NULL);
	DestroyPipelineLayout(dev, pl, NULL);
	DestroyShaderModule(dev, vs, NULL);
	DestroyShaderModule(dev, fs, NULL);
	DestroyFramebuffer(dev, fb, NULL);
	DestroyRenderPass(dev, rp, NULL);
	DestroyImageView(dev, view, NULL);
	DestroyImage(dev, img, NULL);
	FreeMemory(dev, im, NULL);
	DestroyBuffer(dev, buf, NULL);
	FreeMemory(dev, bm, NULL);
	DestroyDevice(dev, NULL);
	DestroyInstance(inst, NULL);
	say("finished: %s %ux%u, %s", mode, n, n, bad_total ? "WRONG" : "all correct");
	return bad_total ? 2 : 0;
}
