// SPDX-License-Identifier: MIT
/*
 * Repeat GPU compute test: out[i] = in[i] * 3 + 7 for 1024 numbers, with
 * 64 guard words, checked on the CPU every round. Loads the Vulkan driver
 * directly with dlopen, without a loader.
 *
 * usage: gpu-loop DRIVER.so MODE COUNT SECONDS
 *   MODE:
 *     reuse  one instance, device, buffers and command buffer; submit repeatedly
 *     churn  one instance and device; create and destroy work objects each round
 *     open   load the driver once; create and destroy instance/device each round
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "calc.spv.h"

#define N		1024u
#define GUARD		64u
#define TOTAL_WORDS	(N + GUARD)
#define POISON		0xdeadbeefu
#define TIMEOUT_NS	5000000000ull
#define TEMP_POLL_NS	250000000ull
#define TEMP_FAIL_NS	2000000000ull
#define REPORT_NS	1000000000ull
#define TEMP_LIMIT_MC	60000l

enum run_mode {
	MODE_REUSE,
	MODE_CHURN,
	MODE_OPEN,
};

struct thermal_mon {
	char temp_path[512];
	long cur_temp;
	long max_temp;
	int have_temp;
	uint64_t last_check_ns;
	uint64_t last_ok_ns;
};

struct vk_ctx {
	PFN_vkGetInstanceProcAddr gipa;
	VkInstance inst;
	VkPhysicalDevice pd;
	VkPhysicalDeviceMemoryProperties mp;
	uint32_t fam;
	VkDevice dev;
	VkQueue q;
	PFN_vkGetDeviceProcAddr gdpa;

	PFN_vkDestroyInstance vkDestroyInstance;
	PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices;
	PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties;
	PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties;
	PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties;
	PFN_vkCreateDevice vkCreateDevice;

	PFN_vkDestroyDevice vkDestroyDevice;
	PFN_vkDeviceWaitIdle vkDeviceWaitIdle;
	PFN_vkGetDeviceQueue vkGetDeviceQueue;
	PFN_vkCreateBuffer vkCreateBuffer;
	PFN_vkDestroyBuffer vkDestroyBuffer;
	PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements;
	PFN_vkAllocateMemory vkAllocateMemory;
	PFN_vkFreeMemory vkFreeMemory;
	PFN_vkBindBufferMemory vkBindBufferMemory;
	PFN_vkMapMemory vkMapMemory;
	PFN_vkUnmapMemory vkUnmapMemory;
	PFN_vkCreateShaderModule vkCreateShaderModule;
	PFN_vkDestroyShaderModule vkDestroyShaderModule;
	PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout;
	PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout;
	PFN_vkCreatePipelineLayout vkCreatePipelineLayout;
	PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout;
	PFN_vkCreateComputePipelines vkCreateComputePipelines;
	PFN_vkDestroyPipeline vkDestroyPipeline;
	PFN_vkCreateDescriptorPool vkCreateDescriptorPool;
	PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool;
	PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets;
	PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets;
	PFN_vkCreateCommandPool vkCreateCommandPool;
	PFN_vkDestroyCommandPool vkDestroyCommandPool;
	PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers;
	PFN_vkBeginCommandBuffer vkBeginCommandBuffer;
	PFN_vkCmdBindPipeline vkCmdBindPipeline;
	PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets;
	PFN_vkCmdDispatch vkCmdDispatch;
	PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier;
	PFN_vkEndCommandBuffer vkEndCommandBuffer;
	PFN_vkCreateFence vkCreateFence;
	PFN_vkDestroyFence vkDestroyFence;
	PFN_vkResetFences vkResetFences;
	PFN_vkQueueSubmit vkQueueSubmit;
	PFN_vkWaitForFences vkWaitForFences;
};

struct vk_work {
	VkBuffer buf[2];
	VkDeviceMemory mem[2];
	uint32_t *map[2];
	VkShaderModule sm;
	VkDescriptorSetLayout sl;
	VkPipelineLayout pl;
	VkPipeline pipe;
	VkDescriptorPool dp;
	VkDescriptorSet ds;
	VkCommandPool cp;
	VkCommandBuffer cb;
	VkFence fence;
};

static FILE *kmsg;

static void __attribute__((format(printf, 1, 2))) say(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	printf("gpu-loop: %s\n", buf);
	fflush(stdout);
	if (kmsg) {
		fprintf(kmsg, "gpu-loop: %s\n", buf);
		fflush(kmsg);
	}
}

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline uint32_t input_val(uint64_t round, uint32_t i)
{
	return i * 2654435761u + (uint32_t)round * 2246822519u + 12345u;
}

static int parse_u64_pos(const char *s, uint64_t *out)
{
	char *end = NULL;
	unsigned long long v;

	if (!s || s[0] < '0' || s[0] > '9')
		return -1;
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || !end || *end != '\0' || v == 0)
		return -1;
	*out = (uint64_t)v;
	return 0;
}

static int thermal_find(struct thermal_mon *tm)
{
	DIR *dir;
	struct dirent *de;

	memset(tm, 0, sizeof(*tm));
	dir = opendir("/sys/class/thermal");
	if (!dir)
		return -1;

	while ((de = readdir(dir)) != NULL) {
		char type_path[512];
		char buf[128];
		FILE *fp;
		size_t len;
		int n;

		if (strncmp(de->d_name, "thermal_zone", 12) != 0)
			continue;
		n = snprintf(type_path, sizeof(type_path),
			     "/sys/class/thermal/%s/type", de->d_name);
		if (n < 0 || (size_t)n >= sizeof(type_path))
			continue;
		fp = fopen(type_path, "r");
		if (!fp)
			continue;
		if (!fgets(buf, sizeof(buf), fp)) {
			fclose(fp);
			continue;
		}
		fclose(fp);
		len = strlen(buf);
		while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
			buf[--len] = '\0';
		if (strcmp(buf, "gpu-thermal") == 0) {
			n = snprintf(tm->temp_path, sizeof(tm->temp_path),
				     "/sys/class/thermal/%s/temp", de->d_name);
			closedir(dir);
			if (n < 0 || (size_t)n >= sizeof(tm->temp_path))
				return -1;
			return 0;
		}
	}
	closedir(dir);
	return -1;
}

static int thermal_read_once(const char *path, long *out)
{
	FILE *fp;
	char buf[64];
	char *end = NULL;
	long val;

	fp = fopen(path, "r");
	if (!fp)
		return -1;
	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	errno = 0;
	val = strtol(buf, &end, 10);
	if (errno != 0 || end == buf ||
	    (*end != '\0' && *end != '\n' && *end != '\r'))
		return -1;
	*out = val;
	return 0;
}

static int thermal_poll(struct thermal_mon *tm, uint64_t now, int force)
{
	long t = 0;

	if (!force && now - tm->last_check_ns < TEMP_POLL_NS)
		return 0;
	tm->last_check_ns = now;

	if (thermal_read_once(tm->temp_path, &t) == 0) {
		tm->cur_temp = t;
		if (!tm->have_temp || t > tm->max_temp)
			tm->max_temp = t;
		tm->have_temp = 1;
		tm->last_ok_ns = now;
		if (t >= TEMP_LIMIT_MC) {
			say("error: GPU temperature %ld mC reached limit %ld mC",
			    t, TEMP_LIMIT_MC);
			return -1;
		}
		return 0;
	}

	if (now - tm->last_ok_ns >= TEMP_FAIL_NS) {
		say("error: GPU temperature unreadable for >= 2 s (%s)",
		    tm->temp_path);
		return -1;
	}
	return 0;
}

static long long read_mem_available_kb(void)
{
	FILE *fp;
	char line[256];
	unsigned long long kb = 0;

	fp = fopen("/proc/meminfo", "r");
	if (!fp)
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, "MemAvailable:", 13) == 0) {
			if (sscanf(line + 13, "%llu", &kb) == 1) {
				fclose(fp);
				return (long long)kb;
			}
			break;
		}
	}
	fclose(fp);
	return -1;
}

static void print_status(const char *tag, uint64_t rounds_done,
			 const struct thermal_mon *tm,
			 double sum_ms, double min_ms, double max_ms)
{
	long long mem_kb = read_mem_available_kb();
	double avg_ms = rounds_done ? (sum_ms / (double)rounds_done) : 0.0;
	char temp_s[32], max_s[32], mem_s[32];

	if (tm->have_temp) {
		snprintf(temp_s, sizeof(temp_s), "%ld", tm->cur_temp);
		snprintf(max_s, sizeof(max_s), "%ld", tm->max_temp);
	} else {
		snprintf(temp_s, sizeof(temp_s), "n/a");
		snprintf(max_s, sizeof(max_s), "n/a");
	}
	if (mem_kb >= 0)
		snprintf(mem_s, sizeof(mem_s), "%lld", mem_kb);
	else
		snprintf(mem_s, sizeof(mem_s), "n/a");

	say("%s: rounds=%llu temp=%s max_temp=%s mem_avail_kB=%s "
	    "ms_avg=%.2f ms_min=%.2f ms_max=%.2f",
	    tag, (unsigned long long)rounds_done,
	    temp_s, max_s, mem_s,
	    avg_ms, rounds_done ? min_ms : 0.0, rounds_done ? max_ms : 0.0);
}

#define LOAD_IP(c, name) do { \
	(c)->name = (PFN_##name)(c)->gipa((c)->inst, #name); \
	if (!(c)->name) { \
		say("round %llu: missing instance proc %s", \
		    (unsigned long long)round, #name); \
		goto err; \
	} \
} while (0)

#define LOAD_DP(c, name) do { \
	(c)->name = (PFN_##name)(c)->gdpa((c)->dev, #name); \
	if (!(c)->name) { \
		say("round %llu: missing device proc %s", \
		    (unsigned long long)round, #name); \
		goto err; \
	} \
} while (0)

#define VK_TRY(call) do { \
	VkResult r_ = (call); \
	if (r_ != VK_SUCCESS) { \
		say("round %llu: %s returned %d", \
		    (unsigned long long)round, #call, r_); \
		goto err; \
	} \
} while (0)

static void vk_ctx_fini(struct vk_ctx *c)
{
	if (c->dev != VK_NULL_HANDLE) {
		if (c->vkDeviceWaitIdle)
			c->vkDeviceWaitIdle(c->dev);
		if (c->vkDestroyDevice)
			c->vkDestroyDevice(c->dev, NULL);
		c->dev = VK_NULL_HANDLE;
	}
	if (c->inst != VK_NULL_HANDLE) {
		if (c->vkDestroyInstance)
			c->vkDestroyInstance(c->inst, NULL);
		c->inst = VK_NULL_HANDLE;
	}
}

static int vk_ctx_init(struct vk_ctx *c, PFN_vkGetInstanceProcAddr gipa,
		       int log_gpu, uint64_t round)
{
	PFN_vkCreateInstance vkCreateInstance;
	VkApplicationInfo app = {
		.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.pApplicationName = "gpu-loop",
		.apiVersion = VK_API_VERSION_1_1,
	};
	VkInstanceCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &app,
	};
	uint32_t n = 1;
	VkResult r;
	VkPhysicalDeviceProperties pp;
	VkQueueFamilyProperties qf[8];
	uint32_t nq = 8, fam;
	float prio = 1.0f;
	VkDeviceQueueCreateInfo dq;
	VkDeviceCreateInfo dci;

	memset(c, 0, sizeof(*c));
	c->gipa = gipa;

	vkCreateInstance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
	if (!vkCreateInstance) {
		say("round %llu: missing vkCreateInstance", (unsigned long long)round);
		return -1;
	}
	VK_TRY(vkCreateInstance(&ici, NULL, &c->inst));

	LOAD_IP(c, vkDestroyInstance);
	LOAD_IP(c, vkEnumeratePhysicalDevices);
	LOAD_IP(c, vkGetPhysicalDeviceProperties);
	LOAD_IP(c, vkGetPhysicalDeviceMemoryProperties);
	LOAD_IP(c, vkGetPhysicalDeviceQueueFamilyProperties);
	LOAD_IP(c, vkCreateDevice);

	r = c->vkEnumeratePhysicalDevices(c->inst, &n, &c->pd);
	if (r < 0 || n != 1) {
		say("round %llu: no GPU found (%d, %u)", (unsigned long long)round, r, n);
		goto err;
	}
	c->vkGetPhysicalDeviceProperties(c->pd, &pp);
	if (log_gpu) {
		say("GPU: %s, Vulkan %u.%u.%u", pp.deviceName,
		    VK_API_VERSION_MAJOR(pp.apiVersion),
		    VK_API_VERSION_MINOR(pp.apiVersion),
		    VK_API_VERSION_PATCH(pp.apiVersion));
	}

	c->vkGetPhysicalDeviceQueueFamilyProperties(c->pd, &nq, qf);
	for (fam = 0; fam < nq && !(qf[fam].queueFlags & VK_QUEUE_COMPUTE_BIT); fam++)
		;
	if (fam == nq) {
		say("round %llu: no compute queue", (unsigned long long)round);
		goto err;
	}
	c->fam = fam;

	dq = (VkDeviceQueueCreateInfo){
		.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = fam,
		.queueCount = 1,
		.pQueuePriorities = &prio,
	};
	dci = (VkDeviceCreateInfo){
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.queueCreateInfoCount = 1,
		.pQueueCreateInfos = &dq,
	};
	VK_TRY(c->vkCreateDevice(c->pd, &dci, NULL, &c->dev));

	c->gdpa = (PFN_vkGetDeviceProcAddr)gipa(c->inst, "vkGetDeviceProcAddr");
	if (!c->gdpa) {
		say("round %llu: missing vkGetDeviceProcAddr", (unsigned long long)round);
		goto err;
	}

	LOAD_DP(c, vkDestroyDevice);
	LOAD_DP(c, vkDeviceWaitIdle);
	LOAD_DP(c, vkGetDeviceQueue);
	LOAD_DP(c, vkCreateBuffer);
	LOAD_DP(c, vkDestroyBuffer);
	LOAD_DP(c, vkGetBufferMemoryRequirements);
	LOAD_DP(c, vkAllocateMemory);
	LOAD_DP(c, vkFreeMemory);
	LOAD_DP(c, vkBindBufferMemory);
	LOAD_DP(c, vkMapMemory);
	LOAD_DP(c, vkUnmapMemory);
	LOAD_DP(c, vkCreateShaderModule);
	LOAD_DP(c, vkDestroyShaderModule);
	LOAD_DP(c, vkCreateDescriptorSetLayout);
	LOAD_DP(c, vkDestroyDescriptorSetLayout);
	LOAD_DP(c, vkCreatePipelineLayout);
	LOAD_DP(c, vkDestroyPipelineLayout);
	LOAD_DP(c, vkCreateComputePipelines);
	LOAD_DP(c, vkDestroyPipeline);
	LOAD_DP(c, vkCreateDescriptorPool);
	LOAD_DP(c, vkDestroyDescriptorPool);
	LOAD_DP(c, vkAllocateDescriptorSets);
	LOAD_DP(c, vkUpdateDescriptorSets);
	LOAD_DP(c, vkCreateCommandPool);
	LOAD_DP(c, vkDestroyCommandPool);
	LOAD_DP(c, vkAllocateCommandBuffers);
	LOAD_DP(c, vkBeginCommandBuffer);
	LOAD_DP(c, vkCmdBindPipeline);
	LOAD_DP(c, vkCmdBindDescriptorSets);
	LOAD_DP(c, vkCmdDispatch);
	LOAD_DP(c, vkCmdPipelineBarrier);
	LOAD_DP(c, vkEndCommandBuffer);
	LOAD_DP(c, vkCreateFence);
	LOAD_DP(c, vkDestroyFence);
	LOAD_DP(c, vkResetFences);
	LOAD_DP(c, vkQueueSubmit);
	LOAD_DP(c, vkWaitForFences);

	c->vkGetDeviceQueue(c->dev, c->fam, 0, &c->q);
	c->vkGetPhysicalDeviceMemoryProperties(c->pd, &c->mp);
	return 0;

err:
	vk_ctx_fini(c);
	return -1;
}

static void vk_work_fini(struct vk_ctx *c, struct vk_work *w)
{
	if (w->fence != VK_NULL_HANDLE)
		c->vkDestroyFence(c->dev, w->fence, NULL);
	if (w->cp != VK_NULL_HANDLE)
		c->vkDestroyCommandPool(c->dev, w->cp, NULL);
	if (w->dp != VK_NULL_HANDLE)
		c->vkDestroyDescriptorPool(c->dev, w->dp, NULL);
	if (w->pipe != VK_NULL_HANDLE)
		c->vkDestroyPipeline(c->dev, w->pipe, NULL);
	if (w->pl != VK_NULL_HANDLE)
		c->vkDestroyPipelineLayout(c->dev, w->pl, NULL);
	if (w->sl != VK_NULL_HANDLE)
		c->vkDestroyDescriptorSetLayout(c->dev, w->sl, NULL);
	if (w->sm != VK_NULL_HANDLE)
		c->vkDestroyShaderModule(c->dev, w->sm, NULL);
	for (uint32_t b = 0; b < 2; b++) {
		if (w->map[b] != NULL)
			c->vkUnmapMemory(c->dev, w->mem[b]);
		if (w->buf[b] != VK_NULL_HANDLE)
			c->vkDestroyBuffer(c->dev, w->buf[b], NULL);
		if (w->mem[b] != VK_NULL_HANDLE)
			c->vkFreeMemory(c->dev, w->mem[b], NULL);
	}
	memset(w, 0, sizeof(*w));
}

static int vk_work_init(struct vk_ctx *c, struct vk_work *w,
			int one_time, uint64_t round)
{
	const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
					   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VkShaderModuleCreateInfo smi = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(calc_spv),
		.pCode = calc_spv,
	};
	VkDescriptorSetLayoutBinding lb[2];
	VkDescriptorSetLayoutCreateInfo sli;
	VkPipelineLayoutCreateInfo pli;
	VkComputePipelineCreateInfo cpi;
	VkDescriptorPoolSize ps = {
		.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		.descriptorCount = 2,
	};
	VkDescriptorPoolCreateInfo dpi = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		.maxSets = 1,
		.poolSizeCount = 1,
		.pPoolSizes = &ps,
	};
	VkDescriptorSetAllocateInfo dai;
	VkCommandPoolCreateInfo cpo = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.queueFamilyIndex = c->fam,
	};
	VkCommandBufferAllocateInfo cai;
	VkCommandBufferBeginInfo cbi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = one_time ? VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT : 0,
	};
	VkMemoryBarrier mb = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
		.dstAccessMask = VK_ACCESS_HOST_READ_BIT,
	};
	VkFenceCreateInfo fi = {
		.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
	};

	memset(w, 0, sizeof(*w));

	for (uint32_t b = 0; b < 2; b++) {
		VkBufferCreateInfo bci = {
			.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
			.size = TOTAL_WORDS * 4u,
			.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
		};
		VkMemoryRequirements mr;
		VkMemoryAllocateInfo mai;
		uint32_t t;

		VK_TRY(c->vkCreateBuffer(c->dev, &bci, NULL, &w->buf[b]));
		c->vkGetBufferMemoryRequirements(c->dev, w->buf[b], &mr);
		for (t = 0; t < c->mp.memoryTypeCount; t++) {
			if ((mr.memoryTypeBits & (1u << t)) &&
			    (c->mp.memoryTypes[t].propertyFlags & want) == want)
				break;
		}
		if (t == c->mp.memoryTypeCount) {
			say("round %llu: no suitable memory type",
			    (unsigned long long)round);
			goto err;
		}
		mai = (VkMemoryAllocateInfo){
			.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
			.allocationSize = mr.size,
			.memoryTypeIndex = t,
		};
		VK_TRY(c->vkAllocateMemory(c->dev, &mai, NULL, &w->mem[b]));
		VK_TRY(c->vkBindBufferMemory(c->dev, w->buf[b], w->mem[b], 0));
		VK_TRY(c->vkMapMemory(c->dev, w->mem[b], 0, VK_WHOLE_SIZE, 0,
				      (void **)&w->map[b]));
	}

	VK_TRY(c->vkCreateShaderModule(c->dev, &smi, NULL, &w->sm));

	for (uint32_t b = 0; b < 2; b++) {
		lb[b] = (VkDescriptorSetLayoutBinding){
			.binding = b,
			.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			.descriptorCount = 1,
			.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
		};
	}
	sli = (VkDescriptorSetLayoutCreateInfo){
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.bindingCount = 2,
		.pBindings = lb,
	};
	VK_TRY(c->vkCreateDescriptorSetLayout(c->dev, &sli, NULL, &w->sl));

	pli = (VkPipelineLayoutCreateInfo){
		.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		.setLayoutCount = 1,
		.pSetLayouts = &w->sl,
	};
	VK_TRY(c->vkCreatePipelineLayout(c->dev, &pli, NULL, &w->pl));

	cpi = (VkComputePipelineCreateInfo){
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_COMPUTE_BIT,
			.module = w->sm,
			.pName = "main",
		},
		.layout = w->pl,
	};
	VK_TRY(c->vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &cpi,
					   NULL, &w->pipe));

	VK_TRY(c->vkCreateDescriptorPool(c->dev, &dpi, NULL, &w->dp));

	dai = (VkDescriptorSetAllocateInfo){
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		.descriptorPool = w->dp,
		.descriptorSetCount = 1,
		.pSetLayouts = &w->sl,
	};
	VK_TRY(c->vkAllocateDescriptorSets(c->dev, &dai, &w->ds));

	for (uint32_t b = 0; b < 2; b++) {
		VkDescriptorBufferInfo bi = {
			.buffer = w->buf[b],
			.offset = 0,
			.range = VK_WHOLE_SIZE,
		};
		VkWriteDescriptorSet wr = {
			.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			.dstSet = w->ds,
			.dstBinding = b,
			.descriptorCount = 1,
			.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			.pBufferInfo = &bi,
		};
		c->vkUpdateDescriptorSets(c->dev, 1, &wr, 0, NULL);
	}

	VK_TRY(c->vkCreateCommandPool(c->dev, &cpo, NULL, &w->cp));

	cai = (VkCommandBufferAllocateInfo){
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = w->cp,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	VK_TRY(c->vkAllocateCommandBuffers(c->dev, &cai, &w->cb));

	VK_TRY(c->vkBeginCommandBuffer(w->cb, &cbi));
	c->vkCmdBindPipeline(w->cb, VK_PIPELINE_BIND_POINT_COMPUTE, w->pipe);
	c->vkCmdBindDescriptorSets(w->cb, VK_PIPELINE_BIND_POINT_COMPUTE,
				   w->pl, 0, 1, &w->ds, 0, NULL);
	c->vkCmdDispatch(w->cb, N / 64u, 1, 1);
	c->vkCmdPipelineBarrier(w->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb,
				0, NULL, 0, NULL);
	VK_TRY(c->vkEndCommandBuffer(w->cb));

	VK_TRY(c->vkCreateFence(c->dev, &fi, NULL, &w->fence));
	return 0;

err:
	vk_work_fini(c, w);
	return -1;
}

static int run_one_submit(struct vk_ctx *c, struct vk_work *w,
			  uint64_t round, int need_reset)
{
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &w->cb,
	};
	VkResult r;

	for (uint32_t i = 0; i < TOTAL_WORDS; i++) {
		w->map[0][i] = input_val(round, i);
		w->map[1][i] = POISON;
	}

	if (need_reset) {
		r = c->vkResetFences(c->dev, 1, &w->fence);
		if (r != VK_SUCCESS) {
			say("round %llu: vkResetFences returned %d",
			    (unsigned long long)round, r);
			return -1;
		}
	}

	r = c->vkQueueSubmit(c->q, 1, &si, w->fence);
	if (r != VK_SUCCESS) {
		say("round %llu: vkQueueSubmit returned %d",
		    (unsigned long long)round, r);
		return -1;
	}

	r = c->vkWaitForFences(c->dev, 1, &w->fence, VK_TRUE, TIMEOUT_NS);
	if (r == VK_TIMEOUT) {
		say("round %llu: fence timed out after 5000 ms (VK_TIMEOUT); "
		    "exiting without cleanup", (unsigned long long)round);
		say("finished: FAILED");
		_exit(1);
	}
	if (r != VK_SUCCESS) {
		say("round %llu: vkWaitForFences returned %d; "
		    "exiting without cleanup", (unsigned long long)round, r);
		say("finished: FAILED");
		_exit(1);
	}

	for (uint32_t i = 0; i < N; i++) {
		uint32_t expect = input_val(round, i) * 3u + 7u;
		uint32_t got = w->map[1][i];

		if (got != expect) {
			say("round %llu: wrong answer at index %u: "
			    "expected %#x, got %#x (input %#x)",
			    (unsigned long long)round, i,
			    expect, got, w->map[0][i]);
			return -1;
		}
	}

	for (uint32_t i = N; i < TOTAL_WORDS; i++) {
		uint32_t got = w->map[1][i];

		if (got != POISON) {
			say("round %llu: output guard changed at index %u: "
			    "expected %#x, got %#x",
			    (unsigned long long)round, i, POISON, got);
			return -1;
		}
	}

	for (uint32_t i = 0; i < TOTAL_WORDS; i++) {
		uint32_t expect = input_val(round, i);
		uint32_t got = w->map[0][i];

		if (got != expect) {
			say("round %llu: input changed at index %u: "
			    "expected %#x, got %#x",
			    (unsigned long long)round, i, expect, got);
			return -1;
		}
	}

	return 0;
}

int main(int argc, char **argv)
{
	enum run_mode mode;
	uint64_t count, seconds, limit_ns;
	struct thermal_mon tm;
	void *so;
	VkResult (*nego)(uint32_t *);
	PFN_vkGetInstanceProcAddr gipa;
	uint32_t ver = 5;
	struct vk_ctx ctx;
	struct vk_work work;
	uint64_t start_ns, last_report_ns;
	uint64_t rounds_done = 0;
	double sum_ms = 0.0, min_ms = 0.0, max_ms = 0.0;
	int failed = 0;

	if (argc != 5) {
		fprintf(stderr, "usage: %s DRIVER.so reuse|churn|open COUNT SECONDS\n",
			argv[0]);
		return 2;
	}
	if (strcmp(argv[2], "reuse") == 0)
		mode = MODE_REUSE;
	else if (strcmp(argv[2], "churn") == 0)
		mode = MODE_CHURN;
	else if (strcmp(argv[2], "open") == 0)
		mode = MODE_OPEN;
	else {
		fprintf(stderr, "usage: %s DRIVER.so reuse|churn|open COUNT SECONDS\n",
			argv[0]);
		return 2;
	}
	if (parse_u64_pos(argv[3], &count) != 0 ||
	    parse_u64_pos(argv[4], &seconds) != 0 ||
	    seconds > UINT64_MAX / 1000000000ull) {
		fprintf(stderr, "error: COUNT and SECONDS must be positive integers\n");
		return 2;
	}
	limit_ns = seconds * 1000000000ull;

	kmsg = fopen("/dev/kmsg", "w");

	if (thermal_find(&tm) != 0) {
		say("error: no thermal_zone with type gpu-thermal");
		say("finished: FAILED");
		if (kmsg)
			fclose(kmsg);
		return 1;
	}

	so = dlopen(argv[1], RTLD_NOW);
	if (!so) {
		say("error: cannot load driver %s: %s", argv[1], dlerror());
		say("finished: FAILED");
		if (kmsg)
			fclose(kmsg);
		return 1;
	}
	nego = (VkResult (*)(uint32_t *))dlsym(so, "vk_icdNegotiateLoaderICDInterfaceVersion");
	if (nego && nego(&ver) != VK_SUCCESS) {
		say("error: ICD interface version refused");
		say("finished: FAILED");
		if (kmsg)
			fclose(kmsg);
		return 1;
	}
	gipa = (PFN_vkGetInstanceProcAddr)dlsym(so, "vk_icdGetInstanceProcAddr");
	if (!gipa) {
		say("error: not a Vulkan driver (no vk_icdGetInstanceProcAddr)");
		say("finished: FAILED");
		if (kmsg)
			fclose(kmsg);
		return 1;
	}

	start_ns = mono_ns();
	last_report_ns = start_ns;
	tm.last_ok_ns = start_ns;
	tm.last_check_ns = start_ns;

	if (thermal_poll(&tm, start_ns, 1) != 0) {
		print_status("summary", rounds_done, &tm, sum_ms, min_ms, max_ms);
		say("finished: FAILED");
		if (kmsg)
			fclose(kmsg);
		return 1;
	}

	say("start: mode=%s count=%llu seconds=%llu thermal=%s",
	    argv[2], (unsigned long long)count,
	    (unsigned long long)seconds, tm.temp_path);

	memset(&ctx, 0, sizeof(ctx));
	memset(&work, 0, sizeof(work));

	if (mode == MODE_REUSE || mode == MODE_CHURN) {
		if (vk_ctx_init(&ctx, gipa, 1, 0) != 0)
			failed = 1;
	}
	if (!failed && mode == MODE_REUSE) {
		if (vk_work_init(&ctx, &work, 0, 0) != 0)
			failed = 1;
	}

	for (uint64_t round = 0; !failed && round < count; round++) {
		uint64_t now = mono_ns();
		uint64_t r0, r1;
		double ms;

		if (now - start_ns >= limit_ns)
			break;
		if (thermal_poll(&tm, now, 0) != 0) {
			failed = 1;
			break;
		}

		r0 = mono_ns();
		switch (mode) {
		case MODE_REUSE:
			if (run_one_submit(&ctx, &work, round, round > 0) != 0)
				failed = 1;
			break;
		case MODE_CHURN:
			if (vk_work_init(&ctx, &work, 1, round) != 0) {
				failed = 1;
			} else {
				if (run_one_submit(&ctx, &work, round, 0) != 0)
					failed = 1;
				vk_work_fini(&ctx, &work);
			}
			break;
		case MODE_OPEN:
			if (vk_ctx_init(&ctx, gipa, round == 0, round) != 0) {
				failed = 1;
			} else if (vk_work_init(&ctx, &work, 1, round) != 0) {
				vk_ctx_fini(&ctx);
				failed = 1;
			} else {
				if (run_one_submit(&ctx, &work, round, 0) != 0)
					failed = 1;
				vk_work_fini(&ctx, &work);
				vk_ctx_fini(&ctx);
			}
			break;
		}
		if (failed)
			break;

		r1 = mono_ns();
		ms = (double)(r1 - r0) / 1e6;
		rounds_done++;
		sum_ms += ms;
		if (rounds_done == 1 || ms < min_ms)
			min_ms = ms;
		if (rounds_done == 1 || ms > max_ms)
			max_ms = ms;

		if (thermal_poll(&tm, r1, 0) != 0) {
			failed = 1;
			break;
		}
		if (r1 - last_report_ns >= REPORT_NS) {
			last_report_ns = r1;
			print_status("status", rounds_done, &tm,
				     sum_ms, min_ms, max_ms);
		}
		if (r1 - start_ns >= limit_ns)
			break;
	}

	if (mode == MODE_REUSE) {
		vk_work_fini(&ctx, &work);
		vk_ctx_fini(&ctx);
	} else if (mode == MODE_CHURN) {
		vk_ctx_fini(&ctx);
	}

	print_status("summary", rounds_done, &tm, sum_ms, min_ms, max_ms);
	say("finished: %s", failed ? "FAILED" : "OK");
	if (kmsg)
		fclose(kmsg);
	return failed ? 1 : 0;
}
