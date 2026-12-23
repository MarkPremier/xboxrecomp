/* Vulkan through vulkan-1.dll (libvulkan.so.1 on Linux), loaded at run time (no import library): the
 * functions the backend calls, as pointers in namespace vkl. */
#pragma once
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#if defined(_WIN32) && !defined(VK_USE_PLATFORM_WIN32_KHR)
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

namespace vkl {

#define VKL_GLOBAL(X)                         \
    X(vkCreateInstance)                       \
    X(vkEnumerateInstanceVersion)             \
    X(vkEnumerateInstanceExtensionProperties) \
    X(vkEnumerateInstanceLayerProperties)

/* The window's surface: SDL makes it on Linux. */
#ifdef _WIN32
#define VKL_INSTANCE_WINDOW(X) X(vkCreateWin32SurfaceKHR)
#else
#define VKL_INSTANCE_WINDOW(X)
#endif

#define VKL_INSTANCE(X)                             \
    X(vkDestroyInstance)                            \
    X(vkEnumeratePhysicalDevices)                   \
    X(vkGetPhysicalDeviceProperties)                \
    X(vkGetPhysicalDeviceProperties2)               \
    X(vkGetPhysicalDeviceFeatures2)                 \
    X(vkGetPhysicalDeviceQueueFamilyProperties)     \
    X(vkGetPhysicalDeviceMemoryProperties)          \
    X(vkGetPhysicalDeviceMemoryProperties2)         \
    X(vkGetPhysicalDeviceFormatProperties)          \
    X(vkGetPhysicalDeviceImageFormatProperties)     \
    X(vkEnumerateDeviceExtensionProperties)         \
    X(vkCreateDevice)                               \
    X(vkGetDeviceProcAddr)                          \
    VKL_INSTANCE_WINDOW(X)                          \
    X(vkDestroySurfaceKHR)                          \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)         \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)    \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR)         \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)

/* Optional: may be null. */
#define VKL_INSTANCE_OPTIONAL(X)       \
    X(vkCreateDebugUtilsMessengerEXT)  \
    X(vkDestroyDebugUtilsMessengerEXT)

#define VKL_DEVICE(X)                        \
    X(vkDestroyDevice)                       \
    X(vkGetDeviceQueue)                      \
    X(vkDeviceWaitIdle)                      \
    X(vkQueueSubmit2)                        \
    X(vkQueueWaitIdle)                       \
    X(vkCreateSemaphore)                     \
    X(vkDestroySemaphore)                    \
    X(vkGetSemaphoreCounterValue)            \
    X(vkWaitSemaphores)                      \
    X(vkCreateCommandPool)                   \
    X(vkDestroyCommandPool)                  \
    X(vkResetCommandPool)                    \
    X(vkAllocateCommandBuffers)              \
    X(vkBeginCommandBuffer)                  \
    X(vkEndCommandBuffer)                    \
    X(vkAllocateMemory)                      \
    X(vkFreeMemory)                          \
    X(vkMapMemory)                           \
    X(vkUnmapMemory)                         \
    X(vkInvalidateMappedMemoryRanges)        \
    X(vkCreateBuffer)                        \
    X(vkDestroyBuffer)                       \
    X(vkGetBufferMemoryRequirements)         \
    X(vkBindBufferMemory)                    \
    X(vkCreateImage)                         \
    X(vkDestroyImage)                        \
    X(vkGetImageMemoryRequirements)          \
    X(vkBindImageMemory)                     \
    X(vkCreateImageView)                     \
    X(vkDestroyImageView)                    \
    X(vkCreateSampler)                       \
    X(vkDestroySampler)                      \
    X(vkCreateShaderModule)                  \
    X(vkDestroyShaderModule)                 \
    X(vkCreateDescriptorSetLayout)           \
    X(vkDestroyDescriptorSetLayout)          \
    X(vkCreatePipelineLayout)                \
    X(vkDestroyPipelineLayout)               \
    X(vkCreatePipelineCache)                 \
    X(vkDestroyPipelineCache)                \
    X(vkGetPipelineCacheData)                \
    X(vkCreateGraphicsPipelines)             \
    X(vkCreateComputePipelines)              \
    X(vkDestroyPipeline)                     \
    X(vkCmdPipelineBarrier2)                 \
    X(vkCmdBeginRendering)                   \
    X(vkCmdEndRendering)                     \
    X(vkCmdBindPipeline)                     \
    X(vkCmdPushDescriptorSetKHR)             \
    X(vkCmdBindVertexBuffers2)               \
    X(vkCmdBindIndexBuffer)                  \
    X(vkCmdSetViewport)                      \
    X(vkCmdSetScissor)                       \
    X(vkCmdSetBlendConstants)                \
    X(vkCmdSetStencilReference)              \
    X(vkCmdSetDepthTestEnable)               \
    X(vkCmdSetDepthWriteEnable)              \
    X(vkCmdSetDepthCompareOp)                \
    X(vkCmdSetStencilTestEnable)             \
    X(vkCmdSetStencilOp)                     \
    X(vkCmdSetStencilCompareMask)            \
    X(vkCmdSetStencilWriteMask)              \
    X(vkCmdDraw)                             \
    X(vkCmdDrawIndexed)                      \
    X(vkCreateQueryPool)                     \
    X(vkDestroyQueryPool)                    \
    X(vkResetQueryPool)                      \
    X(vkGetQueryPoolResults)                 \
    X(vkCmdBeginQuery)                       \
    X(vkCmdEndQuery)                         \
    X(vkCmdWriteTimestamp2)                  \
    X(vkCmdDispatch)                         \
    X(vkCmdClearAttachments)                 \
    X(vkCmdClearColorImage)                  \
    X(vkCmdClearDepthStencilImage)           \
    X(vkCmdCopyBuffer)                       \
    X(vkCmdCopyImage)                        \
    X(vkCmdCopyBufferToImage)                \
    X(vkCmdCopyImageToBuffer)                \
    X(vkCmdResolveImage)                     \
    X(vkCreateSwapchainKHR)                  \
    X(vkDestroySwapchainKHR)                 \
    X(vkGetSwapchainImagesKHR)               \
    X(vkAcquireNextImageKHR)                 \
    X(vkQueuePresentKHR)

#define VKL_DECLARE(name) extern PFN_##name name;
VKL_GLOBAL(VKL_DECLARE)
VKL_INSTANCE(VKL_DECLARE)
VKL_INSTANCE_OPTIONAL(VKL_DECLARE)
VKL_DEVICE(VKL_DECLARE)
#undef VKL_DECLARE

/* vulkan-1.dll and its global functions; false when there is no Vulkan. */
bool LoadGlobal();
/* A swap chain is there: what was started early for it is let go. */
void PresentationReady();
bool LoadInstance(VkInstance instance);
bool LoadDevice(VkDevice device);
PFN_vkGetInstanceProcAddr InstanceProc();
const char *ResultName(VkResult result);

}  // namespace vkl
