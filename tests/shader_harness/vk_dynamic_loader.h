#pragma once

// Optional cross-platform dynamic Vulkan loader for standalone shader_harness
// tools when building without an import library (e.g. Windows without Vulkan SDK).

#if defined(SHADER_HARNESS_DYNAMIC_VULKAN)

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define SHADER_HARNESS_VK_GLOBAL_FUNCS(X) \
	X(vkCreateInstance)

#define SHADER_HARNESS_VK_INSTANCE_FUNCS(X) \
	X(vkDestroyInstance) \
	X(vkEnumeratePhysicalDevices) \
	X(vkGetPhysicalDeviceProperties) \
	X(vkGetPhysicalDeviceFeatures2) \
	X(vkGetPhysicalDeviceMemoryProperties) \
	X(vkGetPhysicalDeviceQueueFamilyProperties) \
	X(vkCreateDevice) \
	X(vkGetDeviceProcAddr)

#define SHADER_HARNESS_VK_DEVICE_FUNCS(X) \
	X(vkDestroyDevice) \
	X(vkGetDeviceQueue) \
	X(vkAllocateCommandBuffers) \
	X(vkAllocateDescriptorSets) \
	X(vkAllocateMemory) \
	X(vkBeginCommandBuffer) \
	X(vkBindBufferMemory) \
	X(vkBindImageMemory) \
	X(vkCmdBeginRendering) \
	X(vkCmdBindDescriptorSets) \
	X(vkCmdBindPipeline) \
	X(vkCmdBindVertexBuffers) \
	X(vkCmdCopyBufferToImage) \
	X(vkCmdCopyImageToBuffer) \
	X(vkCmdDraw) \
	X(vkCmdEndRendering) \
	X(vkCmdPipelineBarrier) \
	X(vkCmdSetScissor) \
	X(vkCmdSetViewport) \
	X(vkCreateBuffer) \
	X(vkCreateCommandPool) \
	X(vkCreateDescriptorPool) \
	X(vkCreateDescriptorSetLayout) \
	X(vkCreateFence) \
	X(vkCreateGraphicsPipelines) \
	X(vkCreateImage) \
	X(vkCreateImageView) \
	X(vkCreatePipelineCache) \
	X(vkCreatePipelineLayout) \
	X(vkCreateSampler) \
	X(vkCreateShaderModule) \
	X(vkDestroyBuffer) \
	X(vkDestroyDescriptorSetLayout) \
	X(vkDestroyPipeline) \
	X(vkDestroyPipelineLayout) \
	X(vkDestroyShaderModule) \
	X(vkEndCommandBuffer) \
	X(vkFreeDescriptorSets) \
	X(vkFreeMemory) \
	X(vkGetBufferMemoryRequirements) \
	X(vkGetImageMemoryRequirements) \
	X(vkMapMemory) \
	X(vkQueueSubmit) \
	X(vkResetCommandBuffer) \
	X(vkResetFences) \
	X(vkUnmapMemory) \
	X(vkUpdateDescriptorSets) \
	X(vkWaitForFences)

static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;

#define SHADER_HARNESS_DECL_VK(fn) static PFN_##fn fn = nullptr;
SHADER_HARNESS_VK_GLOBAL_FUNCS(SHADER_HARNESS_DECL_VK)
SHADER_HARNESS_VK_INSTANCE_FUNCS(SHADER_HARNESS_DECL_VK)
SHADER_HARNESS_VK_DEVICE_FUNCS(SHADER_HARNESS_DECL_VK)
#undef SHADER_HARNESS_DECL_VK

static inline void vkHarnessLoadGlobal()
{
#if defined(_WIN32)
	HMODULE lib = LoadLibraryA("vulkan-1.dll");
	if (!lib)
	{
		fprintf(stderr, "Failed to load vulkan-1.dll\n");
		exit(1);
	}
	vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
		GetProcAddress(lib, "vkGetInstanceProcAddr"));
#else
	void* lib = dlopen("libvulkan.so.1", RTLD_LAZY);
	if (!lib)
		lib = dlopen("libvulkan.so", RTLD_LAZY);
	if (!lib)
	{
		fprintf(stderr, "Failed to load libvulkan.so\n");
		exit(1);
	}
	vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
		dlsym(lib, "vkGetInstanceProcAddr"));
#endif
	if (!vkGetInstanceProcAddr)
	{
		fprintf(stderr, "Failed to resolve vkGetInstanceProcAddr\n");
		exit(1);
	}
#define SHADER_HARNESS_LOAD_GLOBAL(fn) \
	fn = reinterpret_cast<PFN_##fn>(vkGetInstanceProcAddr(nullptr, #fn));
	SHADER_HARNESS_VK_GLOBAL_FUNCS(SHADER_HARNESS_LOAD_GLOBAL)
#undef SHADER_HARNESS_LOAD_GLOBAL
}

static inline void vkHarnessLoadInstance(VkInstance instance)
{
#define SHADER_HARNESS_LOAD_INST(fn) \
	fn = reinterpret_cast<PFN_##fn>(vkGetInstanceProcAddr(instance, #fn));
	SHADER_HARNESS_VK_INSTANCE_FUNCS(SHADER_HARNESS_LOAD_INST)
#undef SHADER_HARNESS_LOAD_INST
}

static inline void vkHarnessLoadDevice(VkDevice device)
{
#define SHADER_HARNESS_LOAD_DEV(fn) \
	fn = reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(device, #fn));
	SHADER_HARNESS_VK_DEVICE_FUNCS(SHADER_HARNESS_LOAD_DEV)
#undef SHADER_HARNESS_LOAD_DEV
	if (!vkCmdBeginRendering)
		vkCmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(vkGetDeviceProcAddr(device, "vkCmdBeginRenderingKHR"));
	if (!vkCmdEndRendering)
		vkCmdEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(vkGetDeviceProcAddr(device, "vkCmdEndRenderingKHR"));
}

#else

#undef VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

static inline void vkHarnessLoadGlobal() {}
static inline void vkHarnessLoadInstance(VkInstance) {}
static inline void vkHarnessLoadDevice(VkDevice) {}

#endif
