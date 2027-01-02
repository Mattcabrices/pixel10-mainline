// SPDX-License-Identifier: MIT
/*
 * The GPU draws a red/green/blue triangle straight into the display's own
 * memory (shared as a dma-buf). No copying by the CPU.
 *
 * usage: gpu-show DRIVER.so MODE SECONDS
 *   MODE: pc     no display: plain memory, 1344x2992 (to check this program)
 *         check  display memory, never shown: 8 angles, every pixel checked
 *         show   the same check, then still for 3 s, then turning for SECONDS
 * The old picture is put back at the end, also after a GPU error.
 * exit: 0 good, 1 setup error, 2 wrong pixels, 3 GPU did not finish, 4 display error
 */
#include <dlfcn.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "show.vert.h"
#include "show.frag.h"

#define TIMEOUT_NS 5000000000ull
#define FMT VK_FORMAT_B8G8R8A8_UNORM	/* same bytes as the display's XRGB8888 */
#define BG_R 0x10
#define BG_G 0x18
#define BG_B 0x30

static int card = -1, shown, quiet, W = 1344, H = 2992;
static uint32_t conn;
static struct drm_mode_crtc old;
static volatile sig_atomic_t quit;
static void on_signal(int s) { (void)s; quit = 1; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int io(unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(card, req, arg);
	while (r < 0 && (errno == EINTR || errno == EAGAIN));
	return r;
}

#define say(...) (printf("gpu-show: " __VA_ARGS__), putchar('\n'), fflush(stdout))

static int restore(void)
{
	if (!shown)
		return 0;
	struct drm_mode_crtc b = { .crtc_id = old.crtc_id, .fb_id = old.fb_id, .x = old.x, .y = old.y,
		.set_connectors_ptr = (uintptr_t)&conn, .count_connectors = 1, .mode_valid = 1, .mode = old.mode };
	int r = -1;

	/* The last flip may still be finishing. */
	for (int i = 0; i < 200 && (r = io(DRM_IOCTL_MODE_SETCRTC, &b)) && errno == EBUSY; i++)
		usleep(2000);
	shown = 0;
	say("%s", r ? "old picture NOT restored" : "old picture restored");
	return r ? -1 : 0;
}

static _Noreturn void die(int code) { restore(); fflush(stdout); _exit(code); }
/* After a lost job nothing more is asked of the GPU; only the old picture comes back. */
#define CK(x) do { if (!quiet) say("about to %.40s", #x); VkResult r_ = (x); if (r_) { \
	say("error %d in %.60s", r_, #x); die(r_ == VK_TIMEOUT || r_ == VK_ERROR_DEVICE_LOST ? 3 : 1); } } while (0)
#define BAD(c, ...) do { say(__VA_ARGS__); die(c); } while (0)
#define I(n) PFN_vk##n n = (PFN_vk##n)gipa(inst, "vk" #n); if (!n) BAD(1, "no " #n);
#define D(n) PFN_vk##n n = (PFN_vk##n)GetDeviceProcAddr(dev, "vk" #n); if (!n) BAD(1, "no " #n);

static void corners(double angle, float p[6])
{
	for (int i = 0; i < 3; i++) {
		double a = angle + i * 2 * M_PI / 3;

		p[2 * i] = (float)(0.85 * sin(a));
		p[2 * i + 1] = (float)(-0.85 * cos(a) * W / H);
	}
}

/* Returns the number of wrong pixels. Near an edge (1/50 pixel) either side is legal. */
static unsigned check(const uint8_t *map, uint32_t pitch, const float p[6], const char *what)
{
	double x[3], y[3], area;
	unsigned shape = 0, color = 0, in = 0, worst = 0;
	uint32_t *row = malloc(W * 4);

	for (int i = 0; i < 3; i++) {
		x[i] = (p[2 * i] + 1.0) * W / 2;
		y[i] = (p[2 * i + 1] + 1.0) * H / 2;
	}
	area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
	for (int j = 0; j < H; j++) {
		memcpy(row, map + (size_t)j * pitch, W * 4);
		for (int i = 0; i < W; i++) {
			double b[3], d = 1e9;
			int c[3] = { row[i] >> 16 & 255, row[i] >> 8 & 255, row[i] & 255 };
			int bg = c[0] == BG_R && c[1] == BG_G && c[2] == BG_B;

			for (int k = 0; k < 3; k++) {
				int m = (k + 1) % 3, n = (k + 2) % 3;
				double e = (x[n] - x[m]) * (j + 0.5 - y[m]) - (y[n] - y[m]) * (i + 0.5 - x[m]);

				b[k] = e / area;
				d = fmin(d, e / copysign(hypot(x[n] - x[m], y[n] - y[m]), area));
			}
			if (fabs(d) < 0.02)
				continue;
			if ((d > 0) == bg) {
				if (!shape++)
					say("%s: wrong shape first at %d,%d: 0x%08x", what, i, j, row[i]);
				continue;
			}
			if (d < 0)
				continue;
			in++;
			unsigned off = 0;
			for (int k = 0; k < 3; k++)
				off = fmax(off, fabs(c[k] - b[k] * 255));
			if (off > worst)
				worst = off;
			if (off > 2 && !color++)
				say("%s: wrong color first at %d,%d: %d %d %d, wanted %.1f %.1f %.1f", what, i, j,
				    c[0], c[1], c[2], b[0] * 255, b[1] * 255, b[2] * 255);
		}
	}
	free(row);
	say("%s: %u triangle pixels, %u wrong shape, %u wrong color (largest difference %u of 255)", what, in, shape, color, worst);
	return shape + color;
}

static long hw_count(const char *name)
{
	char l[1024], *p;
	long n = -1;
	FILE *f = fopen("/proc/interrupts", "r");

	if (!f)
		return -1;
	while (fgets(l, sizeof l, f)) {
		if (!strstr(l, name) || !(p = strchr(l, ':')))
			continue;
		n = 0;
		p++;
		for (;;) {
			char *e;
			long v = strtol(p, &e, 10);

			if (e == p || (*e != ' ' && *e != '\n'))
				break;
			n += v;
			p = e;
		}
	}
	fclose(f);
	return n;
}

/* Only looks at what the screen shows now; changes nothing. */
static void find_screen(void)
{
	uint32_t crtcs[8], conns[8];
	struct drm_mode_card_res res = { .crtc_id_ptr = (uintptr_t)crtcs, .connector_id_ptr = (uintptr_t)conns,
		.count_crtcs = 8, .count_connectors = 8 };

	card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (card < 0 || io(DRM_IOCTL_MODE_GETRESOURCES, &res))
		BAD(4, "card0: %s", strerror(errno));
	for (unsigned i = 0; i < res.count_crtcs && i < 8; i++) {
		struct drm_mode_crtc c = { .crtc_id = crtcs[i] };

		if (!io(DRM_IOCTL_MODE_GETCRTC, &c) && c.mode_valid && c.fb_id) {
			old = c;
			break;
		}
	}
	if (!old.crtc_id)
		BAD(4, "no screen is showing a picture");
	W = old.mode.hdisplay;
	H = old.mode.vdisplay;
	for (unsigned i = 0; i < res.count_connectors && i < 8 && !conn; i++) {
		struct drm_mode_modeinfo one;
		struct drm_mode_get_connector c = { .connector_id = conns[i], .count_modes = 1, .modes_ptr = (uintptr_t)&one };

		if (io(DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.encoder_id)
			continue;
		struct drm_mode_get_encoder e = { .encoder_id = c.encoder_id };
		if (!io(DRM_IOCTL_MODE_GETENCODER, &e) && e.crtc_id == old.crtc_id)
			conn = conns[i];
	}
	if (!conn)
		BAD(4, "no connected screen");
	say("screen %dx%d", W, H);
}

int main(int argc, char **argv)
{
	if (argc < 4)
		return say("usage: gpu-show DRIVER.so pc|check|show SECONDS"), 1;
	int pc = !strcmp(argv[2], "pc"), show = !strcmp(argv[2], "show"), secs = atoi(argv[3]);
	struct sigaction sa = { .sa_handler = on_signal };

	if (!pc && !show && strcmp(argv[2], "check"))
		return say("bad mode"), 1;
	sigaction(SIGINT, &sa, 0);
	sigaction(SIGTERM, &sa, 0);
	sigaction(SIGHUP, &sa, 0);
	signal(SIGPIPE, SIG_IGN);

	struct { uint32_t fb, pitch; uint8_t *map; VkImage img; VkDeviceMemory mem; VkImageView view; VkFramebuffer vfb; } b[2] = { 0 };
	int fds[2] = { -1, -1 };
	if (!pc) {
		find_screen();
		for (int i = 0; i < 2; i++) {
			/* A few spare rows, in case the GPU rounds the height up. */
			struct drm_mode_create_dumb c = { .width = W, .height = (H + 63) & ~63, .bpp = 32 };
			if (io(DRM_IOCTL_MODE_CREATE_DUMB, &c))
				BAD(4, "create buffer: %s", strerror(errno));
			struct drm_mode_map_dumb m = { .handle = c.handle };
			struct drm_prime_handle h = { .handle = c.handle, .flags = DRM_CLOEXEC | DRM_RDWR };
			if (io(DRM_IOCTL_MODE_MAP_DUMB, &m) || io(DRM_IOCTL_PRIME_HANDLE_TO_FD, &h))
				BAD(4, "share buffer: %s", strerror(errno));
			b[i].map = mmap(0, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, m.offset);
			if (b[i].map == MAP_FAILED)
				BAD(4, "mmap: %s", strerror(errno));
			memset(b[i].map, 0x55, c.size);
			struct drm_mode_fb_cmd a = { .width = W, .height = H, .pitch = c.pitch, .bpp = 32, .depth = 24, .handle = c.handle };
			if (io(DRM_IOCTL_MODE_ADDFB, &a))
				BAD(4, "add buffer: %s", strerror(errno));
			b[i].fb = a.fb_id;
			b[i].pitch = c.pitch;
			fds[i] = h.fd;
			say("buffer %d: row %u bytes, %llu bytes", i, c.pitch, (unsigned long long)c.size);
		}
	}

	void *so = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!so)
		BAD(1, "%s", dlerror());
	PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(so, "vk_icdGetInstanceProcAddr");
	VkResult (*neg)(uint32_t *) = (VkResult (*)(uint32_t *))dlsym(so, "vk_icdNegotiateLoaderICDInterfaceVersion");
	uint32_t ver = 5;
	if (neg)
		neg(&ver);
	VkInstance inst = NULL;
	PFN_vkCreateInstance CreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
	CK(CreateInstance(&(VkInstanceCreateInfo){ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &(VkApplicationInfo){ .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
			.apiVersion = VK_API_VERSION_1_2 } }, NULL, &inst));
	I(EnumeratePhysicalDevices) I(GetPhysicalDeviceMemoryProperties) I(CreateDevice) I(GetDeviceProcAddr) I(DestroyInstance)
	VkPhysicalDevice pd;
	uint32_t c = 1;
	VkResult r = EnumeratePhysicalDevices(inst, &c, &pd);
	if ((r && r != VK_INCOMPLETE) || !c)
		BAD(1, "no GPU (%d)", r);
	VkPhysicalDeviceMemoryProperties mp;
	GetPhysicalDeviceMemoryProperties(pd, &mp);
	VkDevice dev;
	float prio = 1;
	const char *ext[] = { "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf",
		"VK_EXT_image_drm_format_modifier", "VK_EXT_queue_family_foreign" };
	/* Queue family 0 draws on this GPU and on the PC's software renderer (checked with gpu-tri). */
	CK(CreateDevice(pd, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
		.pQueueCreateInfos = &(VkDeviceQueueCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
			.queueCount = 1, .pQueuePriorities = &prio },
		.enabledExtensionCount = pc ? 0 : 4, .ppEnabledExtensionNames = ext }, NULL, &dev));
	D(GetDeviceQueue) D(CreateImage) D(GetImageMemoryRequirements) D(GetImageSubresourceLayout) D(BindImageMemory) D(CreateImageView)
	D(AllocateMemory) D(MapMemory) D(CreateRenderPass) D(CreateFramebuffer) D(CreateShaderModule) D(CreatePipelineLayout)
	D(CreateGraphicsPipelines) D(CreateCommandPool) D(AllocateCommandBuffers) D(BeginCommandBuffer) D(EndCommandBuffer)
	D(CmdBeginRenderPass) D(CmdEndRenderPass) D(CmdBindPipeline) D(CmdPushConstants) D(CmdDraw) D(CmdPipelineBarrier)
	D(CreateFence) D(ResetFences) D(WaitForFences) D(QueueSubmit) D(DeviceWaitIdle) D(DestroyPipeline) D(DestroyPipelineLayout)
	D(DestroyShaderModule) D(DestroyFramebuffer) D(DestroyRenderPass) D(DestroyImageView) D(DestroyImage) D(FreeMemory)
	D(DestroyFence) D(DestroyCommandPool) D(DestroyDevice)
	PFN_vkGetMemoryFdPropertiesKHR fdprops = (PFN_vkGetMemoryFdPropertiesKHR)GetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR");
	VkQueue q;
	GetDeviceQueue(dev, 0, 0, &q);

	VkRenderPass rp;
	CK(CreateRenderPass(dev, &(VkRenderPassCreateInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
		.attachmentCount = 1, .pAttachments = &(VkAttachmentDescription){ .format = FMT, .samples = 1,
			.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
			.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
			.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
		.subpassCount = 1, .pSubpasses = &(VkSubpassDescription){ .colorAttachmentCount = 1,
			.pColorAttachments = &(VkAttachmentReference){ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL } } }, NULL, &rp));
	VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	for (int i = 0; i < 2; i++) {
		VkMemoryRequirements mr;
		VkSubresourceLayout lay = { .rowPitch = b[i].pitch };
		VkExternalMemoryImageCreateInfo xi = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
			.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
		VkImageDrmFormatModifierExplicitCreateInfoEXT mod = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
			.pNext = &xi, .drmFormatModifier = 0 /* plain rows */, .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &lay };
		CK(CreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = pc ? NULL : &mod,
			.imageType = VK_IMAGE_TYPE_2D, .format = FMT, .extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = 1,
			.tiling = pc ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
			.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT }, NULL, &b[i].img));
		GetImageMemoryRequirements(dev, b[i].img, &mr);
		uint32_t bits = mr.memoryTypeBits, t = 0, want = pc ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0;
		off_t room = pc ? 0 : lseek(fds[i], 0, SEEK_END);
		if (!pc) {
			VkMemoryFdPropertiesKHR fp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
			if (!fdprops)
				BAD(1, "no GetMemoryFdProperties");
			CK(fdprops(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fds[i], &fp));
			bits &= fp.memoryTypeBits;
			say("GPU needs %llu bytes, buffer has %lld", (unsigned long long)mr.size, (long long)room);
			if ((VkDeviceSize)room < mr.size)
				BAD(1, "display buffer too small for the GPU");
		}
		while (t < mp.memoryTypeCount && (!(bits >> t & 1) || (mp.memoryTypes[t].propertyFlags & want) != want))
			t++;
		if (t == mp.memoryTypeCount)
			BAD(1, "no usable memory type");
		VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = b[i].img };
		VkImportMemoryFdInfoKHR imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &ded,
			.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = fds[i] };
		CK(AllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = pc ? NULL : &imp,
			.allocationSize = pc ? mr.size : (VkDeviceSize)room, .memoryTypeIndex = t }, NULL, &b[i].mem));
		CK(BindImageMemory(dev, b[i].img, b[i].mem, 0));
		if (pc) {
			GetImageSubresourceLayout(dev, b[i].img, &(VkImageSubresource){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 }, &lay);
			CK(MapMemory(dev, b[i].mem, 0, VK_WHOLE_SIZE, 0, (void **)&b[i].map));
			b[i].map += lay.offset;
			b[i].pitch = lay.rowPitch;
		}
		CK(CreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = b[i].img,
			.viewType = VK_IMAGE_VIEW_TYPE_2D, .format = FMT, .subresourceRange = all }, NULL, &b[i].view));
		CK(CreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
			.renderPass = rp, .attachmentCount = 1, .pAttachments = &b[i].view, .width = W, .height = H, .layers = 1 }, NULL, &b[i].vfb));
	}
	VkShaderModule vs, fs;
	VkPipelineLayout pl;
	VkPipeline pipe;
	CK(CreateShaderModule(dev, &(VkShaderModuleCreateInfo){ .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(show_vert), .pCode = show_vert }, NULL, &vs));
	CK(CreateShaderModule(dev, &(VkShaderModuleCreateInfo){ .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(show_frag), .pCode = show_frag }, NULL, &fs));
	CK(CreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		.pushConstantRangeCount = 1, .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_VERTEX_BIT, 0, 24 } }, NULL, &pl));
	VkPipelineShaderStageCreateInfo st[2] = {
		{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
		{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
	CK(CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
		.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
		.pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO },
		.pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
			.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
		.pViewportState = &(VkPipelineViewportStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
			.viewportCount = 1, .pViewports = &(VkViewport){ 0, 0, W, H, 0, 1 },
			.scissorCount = 1, .pScissors = &(VkRect2D){ { 0, 0 }, { W, H } } },
		.pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
			.cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 },
		.pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
			.rasterizationSamples = 1 },
		.pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
			.attachmentCount = 1, .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 15 } },
		.layout = pl, .renderPass = rp }, NULL, &pipe));
	VkCommandPool cp;
	VkCommandBuffer cb;
	VkFence f;
	CK(CreateCommandPool(dev, &(VkCommandPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT }, NULL, &cp));
	CK(AllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = cp, .commandBufferCount = 1 }, &cb));
	CK(CreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &f));

	float p[6];
	VkClearValue bg = { .color.float32 = { BG_R / 255.f, BG_G / 255.f, BG_B / 255.f, 1 } };
	double gpu_sum = 0, gpu_max = 0;
	unsigned frames = 0;
/* Draws one picture into buffer n and waits until the GPU is done with it. */
#define DRAW(n, angle) do { \
	corners(angle, p); \
	CK(BeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO })); \
	CmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, \
		.framebuffer = b[n].vfb, .renderArea.extent = { W, H }, .clearValueCount = 1, .pClearValues = &bg }, VK_SUBPASS_CONTENTS_INLINE); \
	CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); \
	CmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 24, p); \
	CmdDraw(cb, 3, 1, 0, 0); \
	CmdEndRenderPass(cb); \
	CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, pc ? VK_PIPELINE_STAGE_HOST_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, \
		0, 0, NULL, 0, NULL, 1, &(VkImageMemoryBarrier){ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, \
		.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = pc ? VK_ACCESS_HOST_READ_BIT : 0, \
		.oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL, \
		.srcQueueFamilyIndex = pc ? VK_QUEUE_FAMILY_IGNORED : 0, \
		.dstQueueFamilyIndex = pc ? VK_QUEUE_FAMILY_IGNORED : VK_QUEUE_FAMILY_FOREIGN_EXT, .image = b[n].img, .subresourceRange = all }); \
	CK(EndCommandBuffer(cb)); \
	CK(ResetFences(dev, 1, &f)); \
	double g0 = now(); \
	CK(QueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb }, f)); \
	CK(WaitForFences(dev, 1, &f, 1, TIMEOUT_NS)); \
	double g = now() - g0; gpu_sum += g; gpu_max = fmax(gpu_max, g); frames++; quiet = 1; } while (0)

	for (int i = 0; i < 8 && !quit; i++) {
		char s[32];

		DRAW(i & 1, i * 0.37);
		snprintf(s, sizeof s, "angle %d", i);
		if (check(b[i & 1].map, b[i & 1].pitch, p, s))
			BAD(2, "WRONG picture, not shown");
	}
	say("8 pictures right, GPU %.2f ms on average, %.2f ms longest", gpu_sum / frames * 1000, gpu_max * 1000);
	gpu_sum = gpu_max = frames = 0;

	int rc = 0;
	if (show && !quit) {
		DRAW(0, 0.0);
		struct drm_mode_crtc sc = { .crtc_id = old.crtc_id, .fb_id = b[0].fb, .set_connectors_ptr = (uintptr_t)&conn,
			.count_connectors = 1, .mode_valid = 1, .mode = old.mode };
		if (io(DRM_IOCTL_MODE_SETCRTC, &sc))
			BAD(4, "show: %s", strerror(errno));
		shown = 1;
		say("on the screen, still");
		for (int i = 0; i < 30 && !quit; i++)
			usleep(100000);
		long s0 = hw_count("outpath0_frm_start"), d0 = hw_count("outpath0_frm_done"), u0 = hw_count("outpath0_underrun");
		double t0 = now(), worst = 0, last = t0;
		unsigned n = 0, late = 0;
		gpu_sum = gpu_max = frames = 0;
		say("turning");
		while (!quit && now() - t0 < secs) {
			n++;
			DRAW(n & 1, (now() - t0) * 1.2);
			struct drm_mode_crtc_page_flip fl = { .crtc_id = old.crtc_id, .fb_id = b[n & 1].fb, .flags = DRM_MODE_PAGE_FLIP_EVENT };
			double w0 = now();
			while (io(DRM_IOCTL_MODE_PAGE_FLIP, &fl)) {
				if (errno != EBUSY || now() - w0 > 0.3)
					BAD(4, "page flip %u: %s", n, strerror(errno));
				usleep(500);
			}
			struct pollfd pf = { card, POLLIN, 0 };
			char e[256];
			int got = 0;
			while (!got) {
				if (poll(&pf, 1, 1000) <= 0) {
					if (errno == EINTR && now() - w0 < 1)
						continue;
					BAD(4, "the screen stopped answering");
				}
				ssize_t k = read(card, e, sizeof e);
				for (ssize_t i = 0; i + (ssize_t)sizeof(struct drm_event) <= k;) {
					struct drm_event *d = (void *)(e + i);
					if (d->length < sizeof *d)
						break;
					got |= d->type == DRM_EVENT_FLIP_COMPLETE;
					i += d->length;
				}
			}
			double t = now();
			if (n > 1) {
				worst = fmax(worst, t - last);
				late += t - last > 0.012;
			}
			last = t;
		}
		double t = now() - t0;
		say("%u pictures in %.1f s = %.1f per second, longest gap %.1f ms, %u gaps over 12 ms", n, t, n / t, worst * 1000, late);
		say("GPU %.2f ms on average, %.2f ms longest", frames ? gpu_sum / frames * 1000 : 0, gpu_max * 1000);
		say("display hardware: %ld started, %ld sent, %ld underruns", hw_count("outpath0_frm_start") - s0,
		    hw_count("outpath0_frm_done") - d0, hw_count("outpath0_underrun") - u0);
		if (n && check(b[n & 1].map, b[n & 1].pitch, p, "last picture shown"))
			rc = 2;
		if (restore())
			rc = 4;
	}
	CK(DeviceWaitIdle(dev));
	DestroyFence(dev, f, NULL);
	DestroyCommandPool(dev, cp, NULL);
	DestroyPipeline(dev, pipe, NULL);
	DestroyPipelineLayout(dev, pl, NULL);
	DestroyShaderModule(dev, vs, NULL);
	DestroyShaderModule(dev, fs, NULL);
	for (int i = 0; i < 2; i++) {
		DestroyFramebuffer(dev, b[i].vfb, NULL);
		DestroyImageView(dev, b[i].view, NULL);
		DestroyImage(dev, b[i].img, NULL);
		FreeMemory(dev, b[i].mem, NULL);
	}
	DestroyRenderPass(dev, rp, NULL);
	DestroyDevice(dev, NULL);
	DestroyInstance(inst, NULL);
	say("finished: %s", rc ? "WRONG" : "all correct");
	return rc;
}
