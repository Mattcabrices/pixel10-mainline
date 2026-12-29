// SPDX-License-Identifier: MIT
/*
 * First GPU calculation: out[i] = in[i] * 3 + 7 for 1024 numbers, every answer
 * checked on the CPU. Loads the Vulkan driver directly, without a loader.
 *
 * usage: gpu-calc DRIVER.so info|run
 *   info  create a device, submit no work
 *   run   submit the calculation once
 *
 * Nothing is destroyed at the end on purpose: the kernel driver used with this
 * test keeps all GPU memory until restart.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "calc.spv.h"

#define N 1024
#define GUARD 64		/* extra numbers after the end that must not change */
#define POISON 0xdeadbeefu
#define TIMEOUT_NS 5000000000ull

static FILE *kmsg;

#define say(...) do { printf("gpu-calc: " __VA_ARGS__); printf("\n"); fflush(stdout); \
	if (kmsg) { fprintf(kmsg, "gpu-calc: " __VA_ARGS__); fflush(kmsg); } } while (0)
#define die(...) do { say(__VA_ARGS__); say("finished: FAILED"); _exit(1); } while (0)
#define VK(call) do { say("about to %s", #call); VkResult r_ = (call); \
	if (r_ != VK_SUCCESS) die("%s returned %d", #call, r_); } while (0)

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkDevice dev;
static PFN_vkGetDeviceProcAddr gdpa;

#define IP(name) PFN_##name name = (PFN_##name)gipa(inst, #name); if (!name) die("no " #name)
#define DP(name) PFN_##name name = (PFN_##name)gdpa(dev, #name); if (!name) die("no " #name)

int main(int argc, char **argv)
{
	int run;
	void *so;

	if (argc != 3 || (strcmp(argv[2], "info") && strcmp(argv[2], "run"))) {
		fprintf(stderr, "usage: %s DRIVER.so info|run\n", argv[0]);
		return 2;
	}
	run = !strcmp(argv[2], "run");
	kmsg = fopen("/dev/kmsg", "w");

	so = dlopen(argv[1], RTLD_NOW);
	if (!so)
		die("cannot load the driver: %s", dlerror());
	VkResult (*nego)(uint32_t *) = (VkResult (*)(uint32_t *))
		dlsym(so, "vk_icdNegotiateLoaderICDInterfaceVersion");
	uint32_t ver = 5;
	if (nego && nego(&ver))
		die("interface version refused");
	gipa = (PFN_vkGetInstanceProcAddr)dlsym(so, "vk_icdGetInstanceProcAddr");
	if (!gipa)
		die("not a Vulkan driver");

	IP(vkCreateInstance);
	VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.pApplicationName = "gpu-calc", .apiVersion = VK_API_VERSION_1_1 };
	VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &app };
	VK(vkCreateInstance(&ici, NULL, &inst));

	IP(vkEnumeratePhysicalDevices);
	IP(vkGetPhysicalDeviceProperties);
	IP(vkGetPhysicalDeviceMemoryProperties);
	IP(vkGetPhysicalDeviceQueueFamilyProperties);
	IP(vkCreateDevice);
	uint32_t n = 1;
	VkPhysicalDevice pd;
	say("about to look for a GPU");
	VkResult r = vkEnumeratePhysicalDevices(inst, &n, &pd);
	if (r < 0 || n != 1)
		die("no GPU found (%d, %u)", r, n);
	VkPhysicalDeviceProperties pp;
	vkGetPhysicalDeviceProperties(pd, &pp);
	say("GPU: %s, Vulkan %u.%u.%u", pp.deviceName, VK_API_VERSION_MAJOR(pp.apiVersion),
	    VK_API_VERSION_MINOR(pp.apiVersion), VK_API_VERSION_PATCH(pp.apiVersion));

	VkQueueFamilyProperties qf[8];
	uint32_t nq = 8, fam;
	vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
	for (fam = 0; fam < nq && !(qf[fam].queueFlags & VK_QUEUE_COMPUTE_BIT); fam++)
		;
	if (fam == nq)
		die("no compute queue");
	float prio = 1;
	VkDeviceQueueCreateInfo dq = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = fam, .queueCount = 1, .pQueuePriorities = &prio };
	VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.queueCreateInfoCount = 1, .pQueueCreateInfos = &dq };
	VK(vkCreateDevice(pd, &dci, NULL, &dev));
	gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
	if (!gdpa)
		die("no vkGetDeviceProcAddr");

	DP(vkGetDeviceQueue);
	DP(vkCreateBuffer);
	DP(vkGetBufferMemoryRequirements);
	DP(vkAllocateMemory);
	DP(vkBindBufferMemory);
	DP(vkMapMemory);
	DP(vkCreateShaderModule);
	DP(vkCreateDescriptorSetLayout);
	DP(vkCreatePipelineLayout);
	DP(vkCreateComputePipelines);
	DP(vkCreateDescriptorPool);
	DP(vkAllocateDescriptorSets);
	DP(vkUpdateDescriptorSets);
	DP(vkCreateCommandPool);
	DP(vkAllocateCommandBuffers);
	DP(vkBeginCommandBuffer);
	DP(vkCmdBindPipeline);
	DP(vkCmdBindDescriptorSets);
	DP(vkCmdDispatch);
	DP(vkCmdPipelineBarrier);
	DP(vkEndCommandBuffer);
	DP(vkCreateFence);
	DP(vkQueueSubmit);
	DP(vkWaitForFences);

	VkQueue q;
	vkGetDeviceQueue(dev, fam, 0, &q);

	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(pd, &mp);
	const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
					   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VkBuffer buf[2];
	uint32_t *map[2];
	for (int b = 0; b < 2; b++) {
		VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
			.size = (N + GUARD) * 4, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
		VK(vkCreateBuffer(dev, &bci, NULL, &buf[b]));
		VkMemoryRequirements mr;
		vkGetBufferMemoryRequirements(dev, buf[b], &mr);
		uint32_t t;
		for (t = 0; t < mp.memoryTypeCount; t++)
			if ((mr.memoryTypeBits & (1u << t)) &&
			    (mp.memoryTypes[t].propertyFlags & want) == want)
				break;
		if (t == mp.memoryTypeCount)
			die("no suitable memory");
		VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
			.allocationSize = mr.size, .memoryTypeIndex = t };
		VkDeviceMemory mem;
		VK(vkAllocateMemory(dev, &mai, NULL, &mem));
		VK(vkBindBufferMemory(dev, buf[b], mem, 0));
		VK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&map[b]));
	}
	for (uint32_t i = 0; i < N + GUARD; i++) {
		map[0][i] = i * 2654435761u + 12345u;	/* spread over all 32 bits */
		map[1][i] = POISON;
	}

	VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(calc_spv), .pCode = calc_spv };
	VkShaderModule sm;
	VK(vkCreateShaderModule(dev, &smi, NULL, &sm));
	VkDescriptorSetLayoutBinding lb[2];
	for (int b = 0; b < 2; b++)
		lb[b] = (VkDescriptorSetLayoutBinding){ .binding = b, .descriptorCount = 1,
			.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
	VkDescriptorSetLayoutCreateInfo sli = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.bindingCount = 2, .pBindings = lb };
	VkDescriptorSetLayout sl;
	VK(vkCreateDescriptorSetLayout(dev, &sli, NULL, &sl));
	VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		.setLayoutCount = 1, .pSetLayouts = &sl };
	VkPipelineLayout pl;
	VK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
	VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
		.layout = pl };
	VkPipeline pipe;
	VK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe));

	VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
	VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		.maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
	VkDescriptorPool dp;
	VK(vkCreateDescriptorPool(dev, &dpi, NULL, &dp));
	VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		.descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &sl };
	VkDescriptorSet ds;
	VK(vkAllocateDescriptorSets(dev, &dai, &ds));
	for (uint32_t b = 0; b < 2; b++) {
		VkDescriptorBufferInfo bi = { buf[b], 0, VK_WHOLE_SIZE };
		VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			.dstSet = ds, .dstBinding = b, .descriptorCount = 1,
			.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi };
		vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
	}

	VkCommandPoolCreateInfo cpo = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.queueFamilyIndex = fam };
	VkCommandPool cp;
	VK(vkCreateCommandPool(dev, &cpo, NULL, &cp));
	VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
	VkCommandBuffer cb;
	VK(vkAllocateCommandBuffers(dev, &cai, &cb));
	/* The loader normally fills this in; the driver ignores it. */
	VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	VK(vkBeginCommandBuffer(cb, &cbi));
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
	vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
	vkCmdDispatch(cb, N / 64, 1, 1);
	VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
			     0, 1, &mb, 0, NULL, 0, NULL);
	VK(vkEndCommandBuffer(cb));

	if (!run) {
		say("everything is ready, no work submitted");
		say("finished: OK");
		_exit(0);
	}

	VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	VkFence f;
	VK(vkCreateFence(dev, &fi, NULL, &f));
	VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1, .pCommandBuffers = &cb };
	struct timespec a, z;
	usleep(200000);		/* let the live log leave the phone first */
	clock_gettime(CLOCK_MONOTONIC, &a);
	VK(vkQueueSubmit(q, 1, &si, f));
	r = vkWaitForFences(dev, 1, &f, VK_TRUE, TIMEOUT_NS);
	clock_gettime(CLOCK_MONOTONIC, &z);
	say("the GPU %s after %.2f ms (%d)", r == VK_SUCCESS ? "finished" : "did NOT finish",
	    (z.tv_sec - a.tv_sec) * 1e3 + (z.tv_nsec - a.tv_nsec) / 1e6, r);

	uint32_t good = 0, untouched = 0, changed = 0, shown = 0;
	for (uint32_t i = 0; i < N; i++) {
		uint32_t expect = map[0][i] * 3u + 7u, got = map[1][i];

		if (got == expect)
			good++;
		else if (got == POISON)
			untouched++;
		if (got != expect && shown++ < 4)
			say("number %u: input %#x, GPU said %#x, should be %#x", i, map[0][i], got, expect);
	}
	for (uint32_t i = N; i < N + GUARD; i++)
		changed += map[1][i] != POISON;
	for (uint32_t i = 0; i < N + GUARD; i++)
		changed += map[0][i] != i * 2654435761u + 12345u;
	say("example: %u x 3 + 7 = %u", map[0][1], map[1][1]);
	say("%u of %u answers right, %u never written, %u numbers changed that should not have",
	    good, N, untouched, changed);
	if (r != VK_SUCCESS || good != N || changed)
		die("the calculation is not right");
	say("finished: OK");
	_exit(0);
}
