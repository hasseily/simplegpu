// simplegpu backend.
//
// Windows does not let a user-mode program write GPU registers or command
// streams itself: the vendor's kernel driver owns the device and only accepts
// work through a driver interface. This file uses the thinnest documented one
// (the Vulkan driver, loaded straight from vulkan-1.dll with no SDK and no
// framework on top) and confines it here. The parts of Vulkan that the
// "No Graphics API" design removes are simply never used: there are no
// per-draw descriptor sets, no vertex input layouts, no render pass or
// framebuffer objects, and buffers exist only as the backing of gpuMalloc
// blocks. The one descriptor set is the global texture heap.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <stdio.h>
#include <string.h>

#include <vector>

#include "simplegpu.h"

// ---------------------------------------------------------------- driver entry points
#define VK_FUNCTIONS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceFeatures) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkCreateWin32SurfaceKHR) X(vkDestroySurfaceKHR) X(vkCreateDevice) X(vkDestroyDevice) \
    X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) \
    X(vkMapMemory) X(vkGetBufferDeviceAddress) X(vkCreateImage) X(vkDestroyImage) \
    X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandPool) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCreateFence) X(vkDestroyFence) \
    X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkQueueSubmit) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkCmdPipelineBarrier) X(vkCmdBeginRendering) \
    X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdSetViewport) X(vkCmdSetScissor) \
    X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) \
    X(vkCmdPushConstants) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) \
    X(vkCreateSampler) X(vkDestroySampler) X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCmdBindDescriptorSets) \
    X(vkCmdCopyBufferToImage)

#define X(name) static PFN_##name name;
VK_FUNCTIONS(X)
#undef X

// ---------------------------------------------------------------- state
struct GpuTextureImpl
{
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE; // null for swapchain images
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mipCount = 1;
};

struct GpuPipelineImpl
{
    VkPipeline pipeline = VK_NULL_HANDLE;
};

struct GpuCommandBufferImpl
{
    VkCommandBuffer cb = VK_NULL_HANDLE;
};

// One gpuMalloc block: the same bytes at a CPU address and at a GPU address.
struct Allocation
{
    uint8_t* cpu;
    uint64_t gpu;
    size_t size;
    VkBuffer buffer;
    VkDeviceMemory memory;
};

// The two root pointers each draw hands to the shaders.
struct RootPointers
{
    uint64_t vertexData;
    uint64_t pixelData;
};

static struct
{
    HMODULE library;
    HWND hwnd;
    VkInstance instance;
    VkSurfaceKHR surface;
    VkPhysicalDevice physicalDevice;
    VkPhysicalDeviceMemoryProperties memoryProperties;
    VkDevice device;
    uint32_t queueFamily;
    VkQueue queue;
    float lineWidth;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];

    VkSwapchainKHR swapchain;
    VkExtent2D extent;
    std::vector<GpuTextureImpl> backbuffers;
    std::vector<VkSemaphore> renderDone; // one per backbuffer
    GpuTextureImpl depth;
    uint32_t imageIndex;

    // The global texture heap: one array of texture slots, set up once and
    // visible to every draw. Nothing is ever bound per draw.
    VkDescriptorSetLayout heapLayout;
    VkDescriptorPool heapPool;
    VkDescriptorSet heap;
    VkSampler sampler;

    VkPipelineLayout pipelineLayout;
    VkCommandPool commandPool;
    GpuCommandBufferImpl commandBuffer;
    VkSemaphore imageAcquired;
    VkFence frameDone;

    std::vector<Allocation> allocations;
} g;

static char g_error[512] = "";

static bool fail(const char* what, VkResult result = VK_SUCCESS)
{
    if (result != VK_SUCCESS)
        snprintf(g_error, sizeof(g_error), "%s (VkResult %d)", what, int(result));
    else
        snprintf(g_error, sizeof(g_error), "%s", what);
    return false;
}

const char* gpuLastError()
{
    return g_error;
}

const char* gpuDeviceName()
{
    return g.deviceName;
}

static uint32_t findMemoryType(uint32_t allowedTypes, VkMemoryPropertyFlags wanted)
{
    for (uint32_t i = 0; i < g.memoryProperties.memoryTypeCount; i++)
        if ((allowedTypes & (1u << i)) && (g.memoryProperties.memoryTypes[i].propertyFlags & wanted) == wanted)
            return i;
    return UINT32_MAX;
}

// ---------------------------------------------------------------- swapchain
static void destroyTexture(GpuTextureImpl& texture)
{
    if (texture.view)
        vkDestroyImageView(g.device, texture.view, nullptr);
    if (texture.memory) // images we allocated ourselves; swapchain images belong to the swapchain
    {
        vkDestroyImage(g.device, texture.image, nullptr);
        vkFreeMemory(g.device, texture.memory, nullptr);
    }
    texture = GpuTextureImpl();
}

static void destroySwapchainViews()
{
    for (GpuTextureImpl& backbuffer : g.backbuffers)
        destroyTexture(backbuffer);
    g.backbuffers.clear();
    for (VkSemaphore semaphore : g.renderDone)
        vkDestroySemaphore(g.device, semaphore, nullptr);
    g.renderDone.clear();
    destroyTexture(g.depth);
}

static bool createView(GpuTextureImpl& texture, VkFormat format, VkImageAspectFlags aspect)
{
    VkImageViewCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image = texture.image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = format;
    info.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    return vkCreateImageView(g.device, &info, nullptr, &texture.view) == VK_SUCCESS;
}

// Creates (or recreates) the swapchain at the window's current client size.
// Leaves g.extent at 0x0 when the window has no area.
static bool createSwapchain()
{
    vkDeviceWaitIdle(g.device);
    destroySwapchainViews();

    VkSurfaceCapabilitiesKHR caps;
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.physicalDevice, g.surface, &caps);
    if (result != VK_SUCCESS)
        return fail("Could not query the window surface", result);

    g.extent = caps.currentExtent;
    if (g.extent.width == 0 || g.extent.height == 0)
        return true;

    VkSwapchainKHR old = g.swapchain;
    VkSwapchainCreateInfoKHR info = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = g.surface;
    info.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount && info.minImageCount > caps.maxImageCount)
        info.minImageCount = caps.maxImageCount;
    info.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = g.extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR; // vsync
    info.clipped = VK_TRUE;
    info.oldSwapchain = old;
    result = vkCreateSwapchainKHR(g.device, &info, nullptr, &g.swapchain);
    if (old)
        vkDestroySwapchainKHR(g.device, old, nullptr);
    if (result != VK_SUCCESS)
    {
        g.swapchain = VK_NULL_HANDLE;
        g.extent = {0, 0};
        return fail("Could not create the swapchain", result);
    }

    uint32_t count = 0;
    vkGetSwapchainImagesKHR(g.device, g.swapchain, &count, nullptr);
    std::vector<VkImage> images(count);
    vkGetSwapchainImagesKHR(g.device, g.swapchain, &count, images.data());
    g.backbuffers.resize(count);
    g.renderDone.resize(count);
    for (uint32_t i = 0; i < count; i++)
    {
        g.backbuffers[i].image = images[i];
        if (!createView(g.backbuffers[i], VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT))
            return fail("Could not create a backbuffer view");
        VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(g.device, &semaphoreInfo, nullptr, &g.renderDone[i]);
    }

    // Depth buffer matching the window.
    VkImageCreateInfo depthInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    depthInfo.imageType = VK_IMAGE_TYPE_2D;
    depthInfo.format = VK_FORMAT_D32_SFLOAT;
    depthInfo.extent = {g.extent.width, g.extent.height, 1};
    depthInfo.mipLevels = 1;
    depthInfo.arrayLayers = 1;
    depthInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    depthInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (vkCreateImage(g.device, &depthInfo, nullptr, &g.depth.image) != VK_SUCCESS)
        return fail("Could not create the depth buffer");
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(g.device, g.depth.image, &requirements);
    VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = requirements.size;
    allocInfo.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g.device, &allocInfo, nullptr, &g.depth.memory) != VK_SUCCESS)
    {
        vkDestroyImage(g.device, g.depth.image, nullptr);
        g.depth = GpuTextureImpl();
        return fail("Could not allocate the depth buffer");
    }
    vkBindImageMemory(g.device, g.depth.image, g.depth.memory, 0);
    if (!createView(g.depth, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT))
        return fail("Could not create the depth buffer view");
    return true;
}

// ---------------------------------------------------------------- device
bool gpuInit(void* hwnd)
{
    g.hwnd = static_cast<HWND>(hwnd);

    // The driver's front door. This DLL ships with every GPU driver.
    g.library = LoadLibraryA("vulkan-1.dll");
    if (!g.library)
        return fail("vulkan-1.dll not found. Install a current GPU driver.");
    PFN_vkGetInstanceProcAddr getProc =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(g.library, "vkGetInstanceProcAddr"));
    PFN_vkCreateInstance createInstance =
        reinterpret_cast<PFN_vkCreateInstance>(getProc(nullptr, "vkCreateInstance"));

    VkApplicationInfo appInfo = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "simplegpu";
    appInfo.apiVersion = VK_API_VERSION_1_3;
    const char* instanceExtensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo instanceInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instanceInfo.pApplicationInfo = &appInfo;
    instanceInfo.enabledExtensionCount = 2;
    instanceInfo.ppEnabledExtensionNames = instanceExtensions;
    VkResult result = createInstance(&instanceInfo, nullptr, &g.instance);
    if (result != VK_SUCCESS)
        return fail("The GPU driver does not support Vulkan 1.3", result);

#define X(name) \
    name = reinterpret_cast<PFN_##name>(getProc(g.instance, #name)); \
    if (!name) \
        return fail("The GPU driver is missing " #name " (Vulkan 1.3 required)");
    VK_FUNCTIONS(X)
#undef X

    VkWin32SurfaceCreateInfoKHR surfaceInfo = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    surfaceInfo.hinstance = GetModuleHandleA(nullptr);
    surfaceInfo.hwnd = g.hwnd;
    result = vkCreateWin32SurfaceKHR(g.instance, &surfaceInfo, nullptr, &g.surface);
    if (result != VK_SUCCESS)
        return fail("Could not attach to the window", result);

    // Pick a GPU that can present to the window; prefer a discrete one.
    uint32_t deviceCount = 0;
    vkEnumeratePhysicalDevices(g.instance, &deviceCount, nullptr);
    std::vector<VkPhysicalDevice> devices(deviceCount);
    vkEnumeratePhysicalDevices(g.instance, &deviceCount, devices.data());
    int bestScore = -1;
    for (VkPhysicalDevice device : devices)
    {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(device, &properties);
        if (properties.apiVersion < VK_API_VERSION_1_3)
            continue;
        uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, families.data());
        for (uint32_t family = 0; family < familyCount; family++)
        {
            VkBool32 canPresent = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(device, family, g.surface, &canPresent);
            if (!canPresent || !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                continue;
            int score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
            if (score > bestScore)
            {
                bestScore = score;
                g.physicalDevice = device;
                g.queueFamily = family;
                memcpy(g.deviceName, properties.deviceName, sizeof(g.deviceName));
            }
            break;
        }
    }
    if (bestScore < 0)
        return fail("No GPU with a Vulkan 1.3 driver can present to this window");
    vkGetPhysicalDeviceMemoryProperties(g.physicalDevice, &g.memoryProperties);

    uint32_t formatCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.physicalDevice, g.surface, &formatCount, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.physicalDevice, g.surface, &formatCount, formats.data());
    bool hasFormat = false;
    for (const VkSurfaceFormatKHR& format : formats)
        hasFormat |= format.format == VK_FORMAT_B8G8R8A8_UNORM;
    if (!hasFormat)
        return fail("The window surface does not offer a BGRA8 backbuffer");

    VkPhysicalDeviceFeatures available;
    vkGetPhysicalDeviceFeatures(g.physicalDevice, &available);
    g.lineWidth = available.wideLines ? 2.0f : 1.0f;

    // The features the whole design rests on: shaders may follow 64-bit
    // pointers into GPU memory, and render passes need no objects.
    VkPhysicalDeviceVulkan13Features features13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    features13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceVulkan12Features features12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    features12.pNext = &features13;
    features12.bufferDeviceAddress = VK_TRUE;
    features12.scalarBlockLayout = VK_TRUE;
    features12.descriptorBindingPartiallyBound = VK_TRUE; // unused texture heap slots may stay empty
    VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features.pNext = &features12;
    features.features.shaderInt64 = VK_TRUE;
    features.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE; // index the texture heap with data
    features.features.wideLines = available.wideLines;
    features.features.samplerAnisotropy = available.samplerAnisotropy;

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueInfo.queueFamilyIndex = g.queueFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    const char* deviceExtensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    deviceInfo.pNext = &features;
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    deviceInfo.enabledExtensionCount = 1;
    deviceInfo.ppEnabledExtensionNames = deviceExtensions;
    result = vkCreateDevice(g.physicalDevice, &deviceInfo, nullptr, &g.device);
    if (result != VK_SUCCESS)
        return fail("The GPU does not support GPU pointers in shaders (buffer device address)", result);
    vkGetDeviceQueue(g.device, g.queueFamily, 0, &g.queue);

    // The texture heap, created once for the lifetime of the device.
    VkDescriptorBindingFlags heapFlags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo heapFlagsInfo = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    heapFlagsInfo.bindingCount = 1;
    heapFlagsInfo.pBindingFlags = &heapFlags;
    VkDescriptorSetLayoutBinding heapBinding = {};
    heapBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    heapBinding.descriptorCount = GPU_TEXTURE_HEAP_SIZE;
    heapBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo heapLayoutInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    heapLayoutInfo.pNext = &heapFlagsInfo;
    heapLayoutInfo.bindingCount = 1;
    heapLayoutInfo.pBindings = &heapBinding;
    vkCreateDescriptorSetLayout(g.device, &heapLayoutInfo, nullptr, &g.heapLayout);
    VkDescriptorPoolSize heapSize = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, GPU_TEXTURE_HEAP_SIZE};
    VkDescriptorPoolCreateInfo heapPoolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    heapPoolInfo.maxSets = 1;
    heapPoolInfo.poolSizeCount = 1;
    heapPoolInfo.pPoolSizes = &heapSize;
    vkCreateDescriptorPool(g.device, &heapPoolInfo, nullptr, &g.heapPool);
    VkDescriptorSetAllocateInfo heapAllocInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    heapAllocInfo.descriptorPool = g.heapPool;
    heapAllocInfo.descriptorSetCount = 1;
    heapAllocInfo.pSetLayouts = &g.heapLayout;
    result = vkAllocateDescriptorSets(g.device, &heapAllocInfo, &g.heap);
    if (result != VK_SUCCESS)
        return fail("Could not create the texture heap", result);

    VkSamplerCreateInfo samplerInfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR; // trilinear
    samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
    samplerInfo.anisotropyEnable = available.samplerAnisotropy; // keeps steep faces sharp
    samplerInfo.maxAnisotropy = 8.0f;
    vkCreateSampler(g.device, &samplerInfo, nullptr, &g.sampler);

    // The only per-draw "binding" that exists: 16 bytes holding the two root pointers.
    VkPushConstantRange range = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(RootPointers)};
    VkPipelineLayoutCreateInfo layoutInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &g.heapLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &range;
    vkCreatePipelineLayout(g.device, &layoutInfo, nullptr, &g.pipelineLayout);

    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.queueFamilyIndex = g.queueFamily;
    vkCreateCommandPool(g.device, &poolInfo, nullptr, &g.commandPool);
    VkCommandBufferAllocateInfo commandInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commandInfo.commandPool = g.commandPool;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    vkAllocateCommandBuffers(g.device, &commandInfo, &g.commandBuffer.cb);

    VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(g.device, &semaphoreInfo, nullptr, &g.imageAcquired);
    VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(g.device, &fenceInfo, nullptr, &g.frameDone);

    return createSwapchain();
}

void gpuShutdown()
{
    if (g.device)
    {
        vkDeviceWaitIdle(g.device);
        destroySwapchainViews();
        if (g.swapchain)
            vkDestroySwapchainKHR(g.device, g.swapchain, nullptr);
        for (const Allocation& allocation : g.allocations)
        {
            vkDestroyBuffer(g.device, allocation.buffer, nullptr);
            vkFreeMemory(g.device, allocation.memory, nullptr);
        }
        g.allocations.clear();
        vkDestroyFence(g.device, g.frameDone, nullptr);
        vkDestroySemaphore(g.device, g.imageAcquired, nullptr);
        vkDestroyCommandPool(g.device, g.commandPool, nullptr);
        vkDestroyPipelineLayout(g.device, g.pipelineLayout, nullptr);
        vkDestroySampler(g.device, g.sampler, nullptr);
        vkDestroyDescriptorPool(g.device, g.heapPool, nullptr);
        vkDestroyDescriptorSetLayout(g.device, g.heapLayout, nullptr);
        vkDestroyDevice(g.device, nullptr);
    }
    if (g.instance)
    {
        if (g.surface)
            vkDestroySurfaceKHR(g.instance, g.surface, nullptr);
        vkDestroyInstance(g.instance, nullptr);
    }
    if (g.library)
        FreeLibrary(g.library);
    g = {};
}

// ---------------------------------------------------------------- memory
void* gpuMalloc(size_t bytes, GpuMemory)
{
    Allocation allocation = {};
    allocation.size = bytes;

    // The buffer object is only the driver's handle for "a range of GPU
    // address space"; the application never sees it.
    VkBufferCreateInfo bufferInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufferInfo.size = bytes;
    bufferInfo.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkResult result = vkCreateBuffer(g.device, &bufferInfo, nullptr, &allocation.buffer);
    if (result != VK_SUCCESS)
    {
        fail("gpuMalloc failed", result);
        return nullptr;
    }

    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(g.device, allocation.buffer, &requirements);
    VkMemoryAllocateFlagsInfo flagsInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.pNext = &flagsInfo;
    allocInfo.allocationSize = requirements.size;
    allocInfo.memoryTypeIndex = findMemoryType(
        requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped = nullptr;
    result = allocInfo.memoryTypeIndex == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                                                     : vkAllocateMemory(g.device, &allocInfo, nullptr, &allocation.memory);
    if (result == VK_SUCCESS)
        result = vkBindBufferMemory(g.device, allocation.buffer, allocation.memory, 0);
    if (result == VK_SUCCESS)
        result = vkMapMemory(g.device, allocation.memory, 0, VK_WHOLE_SIZE, 0, &mapped); // stays mapped
    if (result != VK_SUCCESS)
    {
        vkDestroyBuffer(g.device, allocation.buffer, nullptr);
        if (allocation.memory)
            vkFreeMemory(g.device, allocation.memory, nullptr);
        fail("gpuMalloc failed", result);
        return nullptr;
    }

    VkBufferDeviceAddressInfo addressInfo = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    addressInfo.buffer = allocation.buffer;
    allocation.gpu = vkGetBufferDeviceAddress(g.device, &addressInfo);
    allocation.cpu = static_cast<uint8_t*>(mapped);
    g.allocations.push_back(allocation);
    return mapped;
}

void gpuFree(void* ptr)
{
    for (size_t i = 0; i < g.allocations.size(); i++)
    {
        if (g.allocations[i].cpu != ptr)
            continue;
        vkDeviceWaitIdle(g.device); // the GPU may still be reading it
        vkDestroyBuffer(g.device, g.allocations[i].buffer, nullptr);
        vkFreeMemory(g.device, g.allocations[i].memory, nullptr);
        g.allocations.erase(g.allocations.begin() + i);
        return;
    }
}

void* gpuHostToDevicePointer(const void* ptr)
{
    const uint8_t* cpu = static_cast<const uint8_t*>(ptr);
    for (const Allocation& allocation : g.allocations)
        if (cpu >= allocation.cpu && cpu < allocation.cpu + allocation.size)
            return reinterpret_cast<void*>(allocation.gpu + uint64_t(cpu - allocation.cpu));
    return nullptr;
}

// The driver's copy and index-fetch commands still take a buffer handle, so
// the backend maps a GPU pointer back to the gpuMalloc block that contains it.
static const Allocation* findAllocation(const void* gpuPointer)
{
    uint64_t address = uint64_t(gpuPointer);
    for (const Allocation& allocation : g.allocations)
        if (address >= allocation.gpu && address < allocation.gpu + allocation.size)
            return &allocation;
    return nullptr;
}

// ---------------------------------------------------------------- pipelines
static VkShaderModule createShader(ByteSpan ir)
{
    VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = ir.size;
    info.pCode = reinterpret_cast<const uint32_t*>(ir.data);
    VkShaderModule module = VK_NULL_HANDLE;
    vkCreateShaderModule(g.device, &info, nullptr, &module);
    return module;
}

static VkFormat toVkFormat(GpuFormat format)
{
    switch (format)
    {
    case FORMAT_BGRA8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
    case FORMAT_D32_FLOAT: return VK_FORMAT_D32_SFLOAT;
    case FORMAT_RGBA8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    default: return VK_FORMAT_UNDEFINED;
    }
}

GpuPipeline gpuCreateGraphicsPipeline(ByteSpan vertexIR, ByteSpan pixelIR, const GpuRasterDesc& desc)
{
    VkShaderModule vertexShader = createShader(vertexIR);
    VkShaderModule pixelShader = createShader(pixelIR);

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertexShader;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = pixelShader;
    stages[1].pName = "main";

    // Deliberately empty: vertices are fetched by the shader through a pointer.
    VkPipelineVertexInputStateCreateInfo vertexInput = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};

    VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = desc.topology == TOPOLOGY_LINE_LIST ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                            : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewport = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = desc.topology == TOPOLOGY_LINE_LIST ? g.lineWidth : 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // Depth test, write and compare are set per draw with gpuSetDepthState.
    VkPipelineDepthStencilStateCreateInfo depthStencil = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};

    VkPipelineColorBlendAttachmentState blendAttachment = {};
    blendAttachment.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo blend = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &blendAttachment;

    const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
    VkPipelineDynamicStateCreateInfo dynamic = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 5;
    dynamic.pDynamicStates = dynamicStates;

    VkFormat colorFormat = toVkFormat(desc.colorFormat);
    VkPipelineRenderingCreateInfo rendering = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &colorFormat;
    rendering.depthAttachmentFormat = toVkFormat(desc.depthFormat);

    VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &rendering;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertexInput;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDepthStencilState = &depthStencil;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = g.pipelineLayout;

    VkPipeline pipeline = VK_NULL_HANDLE;
    VkResult result = vertexShader && pixelShader
                          ? vkCreateGraphicsPipelines(g.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline)
                          : VK_ERROR_INVALID_SHADER_NV;
    if (vertexShader)
        vkDestroyShaderModule(g.device, vertexShader, nullptr);
    if (pixelShader)
        vkDestroyShaderModule(g.device, pixelShader, nullptr);
    if (result != VK_SUCCESS)
    {
        fail("Could not create the graphics pipeline", result);
        return nullptr;
    }
    GpuPipelineImpl* impl = new GpuPipelineImpl;
    impl->pipeline = pipeline;
    return impl;
}

void gpuFreePipeline(GpuPipeline pipeline)
{
    if (!pipeline)
        return;
    vkDeviceWaitIdle(g.device);
    vkDestroyPipeline(g.device, pipeline->pipeline, nullptr);
    delete pipeline;
}

// ---------------------------------------------------------------- textures
GpuTexture gpuCreateTexture(const GpuTextureDesc& desc)
{
    GpuTextureImpl texture;
    texture.width = desc.width;
    texture.height = desc.height;
    texture.mipCount = desc.mipCount ? desc.mipCount : 1;

    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = toVkFormat(desc.format);
    info.extent = {desc.width, desc.height, 1};
    info.mipLevels = texture.mipCount;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkResult result = vkCreateImage(g.device, &info, nullptr, &texture.image);
    if (result != VK_SUCCESS)
    {
        fail("Could not create the texture", result);
        return nullptr;
    }
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(g.device, texture.image, &requirements);
    VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.allocationSize = requirements.size;
    allocInfo.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    result = vkAllocateMemory(g.device, &allocInfo, nullptr, &texture.memory);
    if (result != VK_SUCCESS)
    {
        vkDestroyImage(g.device, texture.image, nullptr);
        fail("Could not allocate the texture", result);
        return nullptr;
    }
    vkBindImageMemory(g.device, texture.image, texture.memory, 0);
    if (!createView(texture, info.format, VK_IMAGE_ASPECT_COLOR_BIT))
    {
        destroyTexture(texture);
        fail("Could not create the texture view");
        return nullptr;
    }
    return new GpuTextureImpl(texture);
}

void gpuFreeTexture(GpuTexture texture)
{
    if (!texture)
        return;
    vkDeviceWaitIdle(g.device);
    destroyTexture(*texture);
    delete texture;
}

void gpuSetTextureHeapEntry(uint32_t index, GpuTexture texture)
{
    if (index >= GPU_TEXTURE_HEAP_SIZE || !texture)
        return;
    vkDeviceWaitIdle(g.device); // the heap may be in use by the frame in flight
    VkDescriptorImageInfo image = {g.sampler, texture->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g.heap;
    write.dstArrayElement = index;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image;
    vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
}

// ---------------------------------------------------------------- frame
static void transition(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect, VkImageLayout from,
                       VkImageLayout to, VkAccessFlags sourceAccess, VkAccessFlags destinationAccess,
                       VkPipelineStageFlags sourceStage, VkPipelineStageFlags destinationStage)
{
    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = sourceAccess;
    barrier.dstAccessMask = destinationAccess;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    vkCmdPipelineBarrier(cb, sourceStage, destinationStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

bool gpuBeginFrame(GpuFrame* frame)
{
    // One frame in flight: once the previous frame is done the CPU is free to
    // overwrite any GPU memory it wants for the next one.
    vkWaitForFences(g.device, 1, &g.frameDone, VK_TRUE, UINT64_MAX);

    RECT client;
    GetClientRect(g.hwnd, &client);
    if (client.right <= 0 || client.bottom <= 0)
        return false;
    if (!g.swapchain || g.extent.width != uint32_t(client.right) || g.extent.height != uint32_t(client.bottom))
        if (!createSwapchain() || g.extent.width == 0 || g.extent.height == 0)
            return false;

    VkResult result =
        vkAcquireNextImageKHR(g.device, g.swapchain, UINT64_MAX, g.imageAcquired, VK_NULL_HANDLE, &g.imageIndex);
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
    {
        g.extent = {0, 0}; // forces a rebuild on the next frame
        return false;
    }

    VkCommandBuffer cb = g.commandBuffer.cb;
    vkResetCommandPool(g.device, g.commandPool, 0);
    VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &beginInfo);

    transition(cb, g.backbuffers[g.imageIndex].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    transition(cb, g.depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);

    frame->commandBuffer = &g.commandBuffer;
    frame->color = &g.backbuffers[g.imageIndex];
    frame->depth = &g.depth;
    frame->width = g.extent.width;
    frame->height = g.extent.height;
    return true;
}

void gpuEndFrame()
{
    VkCommandBuffer cb = g.commandBuffer.cb;
    transition(cb, g.backbuffers[g.imageIndex].image, VK_IMAGE_ASPECT_COLOR_BIT,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vkEndCommandBuffer(cb);

    vkResetFences(g.device, 1, &g.frameDone);
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &g.imageAcquired;
    submit.pWaitDstStageMask = &waitStage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cb;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &g.renderDone[g.imageIndex];
    vkQueueSubmit(g.queue, 1, &submit, g.frameDone);

    VkPresentInfoKHR present = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &g.renderDone[g.imageIndex];
    present.swapchainCount = 1;
    present.pSwapchains = &g.swapchain;
    present.pImageIndices = &g.imageIndex;
    VkResult result = vkQueuePresentKHR(g.queue, &present);
    if (result != VK_SUCCESS)
        g.extent = {0, 0}; // out of date: rebuild on the next frame
}

// ---------------------------------------------------------------- commands
void gpuCopyToTexture(GpuCommandBuffer cb, GpuTexture texture, const void* pixels)
{
    const Allocation* source = findAllocation(pixels);
    if (!source)
        return;
    transition(cb->cb, texture->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // The mip levels sit one after another in the source memory.
    std::vector<VkBufferImageCopy> regions(texture->mipCount);
    uint64_t offset = uint64_t(pixels) - source->gpu;
    uint32_t width = texture->width, height = texture->height;
    for (uint32_t level = 0; level < texture->mipCount; level++)
    {
        regions[level] = {};
        regions[level].bufferOffset = offset;
        regions[level].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
        regions[level].imageExtent = {width, height, 1};
        offset += uint64_t(width) * height * 4;
        width = width > 1 ? width / 2 : 1;
        height = height > 1 ? height / 2 : 1;
    }
    vkCmdCopyBufferToImage(cb->cb, source->buffer, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           texture->mipCount, regions.data());
    transition(cb->cb, texture->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

void gpuBeginRenderPass(GpuCommandBuffer cb, const GpuRenderPassDesc& desc)
{
    VkRenderingAttachmentInfo color = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = desc.color->view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = desc.colorLoad == LOAD_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    memcpy(color.clearValue.color.float32, desc.clearColor, sizeof(desc.clearColor));

    VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (desc.depth)
    {
        depth.imageView = desc.depth->view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = desc.depthLoad == LOAD_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil.depth = desc.clearDepth;
    }

    VkRenderingInfo info = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea = {{0, 0}, g.extent};
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &color;
    info.pDepthAttachment = desc.depth ? &depth : nullptr;
    vkCmdBeginRendering(cb->cb, &info);

    VkViewport viewport = {0, 0, float(g.extent.width), float(g.extent.height), 0, 1};
    VkRect2D scissor = {{0, 0}, g.extent};
    vkCmdSetViewport(cb->cb, 0, 1, &viewport);
    vkCmdSetScissor(cb->cb, 0, 1, &scissor);
    vkCmdBindDescriptorSets(cb->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipelineLayout, 0, 1, &g.heap, 0, nullptr);
    gpuSetDepthState(cb, GpuDepthDesc());
}

void gpuEndRenderPass(GpuCommandBuffer cb)
{
    vkCmdEndRendering(cb->cb);
}

void gpuSetPipeline(GpuCommandBuffer cb, GpuPipeline pipeline)
{
    vkCmdBindPipeline(cb->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline);
}

void gpuSetDepthState(GpuCommandBuffer cb, const GpuDepthDesc& desc)
{
    VkCompareOp compare = desc.compare == OP_LESS         ? VK_COMPARE_OP_LESS
                          : desc.compare == OP_LESS_EQUAL ? VK_COMPARE_OP_LESS_OR_EQUAL
                                                          : VK_COMPARE_OP_ALWAYS;
    vkCmdSetDepthTestEnable(cb->cb, desc.test);
    vkCmdSetDepthWriteEnable(cb->cb, desc.write);
    vkCmdSetDepthCompareOp(cb->cb, compare);
}

void gpuDrawIndexedInstanced(GpuCommandBuffer cb, const void* vertexData, const void* pixelData,
                             const uint32_t* indices, uint32_t indexCount, uint32_t instanceCount)
{
    RootPointers root = {uint64_t(vertexData), uint64_t(pixelData)};
    vkCmdPushConstants(cb->cb, g.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(root), &root);

    const Allocation* indexBlock = findAllocation(indices);
    if (!indexBlock)
        return;
    vkCmdBindIndexBuffer(cb->cb, indexBlock->buffer, uint64_t(indices) - indexBlock->gpu, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cb->cb, indexCount, instanceCount, 0, 0, 0);
}
