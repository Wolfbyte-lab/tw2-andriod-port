#define VK_USE_PLATFORM_ANDROID_KHR
#include "vk_renderer.h"
#include <vulkan/vulkan.h>
#include <android/log.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <vector>
#include <chrono>
#include "tw2_log.h"

#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
// tw2de (2026-12-08): in the side-by-side build volk is compiled into this same
// library and defines a *variable* with each Vulkan entry point's name. A direct call
// to such a name branches to the variable's storage instead of to the function, which
// is exactly the crash at InitCoreDevice: pc was base+0x698e528, the address of volk's
// vkCreateInstance variable. Bind the same symbols under local names and call through
// their values. The shipped build has no volk, so this block compiles out there and
// the calls stay direct, as they were in v38.
extern "C" {
extern PFN_vkAcquireNextImageKHR L_vkAcquireNextImageKHR asm("vkAcquireNextImageKHR");
extern PFN_vkAllocateCommandBuffers L_vkAllocateCommandBuffers asm("vkAllocateCommandBuffers");
extern PFN_vkBeginCommandBuffer L_vkBeginCommandBuffer asm("vkBeginCommandBuffer");
extern PFN_vkCmdBeginRenderPass L_vkCmdBeginRenderPass asm("vkCmdBeginRenderPass");
extern PFN_vkCmdEndRenderPass L_vkCmdEndRenderPass asm("vkCmdEndRenderPass");
extern PFN_vkCreateAndroidSurfaceKHR L_vkCreateAndroidSurfaceKHR asm("vkCreateAndroidSurfaceKHR");
extern PFN_vkCreateCommandPool L_vkCreateCommandPool asm("vkCreateCommandPool");
extern PFN_vkCreateDevice L_vkCreateDevice asm("vkCreateDevice");
extern PFN_vkCreateFence L_vkCreateFence asm("vkCreateFence");
extern PFN_vkCreateFramebuffer L_vkCreateFramebuffer asm("vkCreateFramebuffer");
extern PFN_vkCreateImageView L_vkCreateImageView asm("vkCreateImageView");
extern PFN_vkCreateInstance L_vkCreateInstance asm("vkCreateInstance");
extern PFN_vkCreateRenderPass L_vkCreateRenderPass asm("vkCreateRenderPass");
extern PFN_vkCreateSemaphore L_vkCreateSemaphore asm("vkCreateSemaphore");
extern PFN_vkCreateSwapchainKHR L_vkCreateSwapchainKHR asm("vkCreateSwapchainKHR");
extern PFN_vkDestroyFramebuffer L_vkDestroyFramebuffer asm("vkDestroyFramebuffer");
extern PFN_vkDestroyImageView L_vkDestroyImageView asm("vkDestroyImageView");
extern PFN_vkDestroyRenderPass L_vkDestroyRenderPass asm("vkDestroyRenderPass");
extern PFN_vkDestroySurfaceKHR L_vkDestroySurfaceKHR asm("vkDestroySurfaceKHR");
extern PFN_vkDestroySwapchainKHR L_vkDestroySwapchainKHR asm("vkDestroySwapchainKHR");
extern PFN_vkDeviceWaitIdle L_vkDeviceWaitIdle asm("vkDeviceWaitIdle");
extern PFN_vkEndCommandBuffer L_vkEndCommandBuffer asm("vkEndCommandBuffer");
extern PFN_vkEnumeratePhysicalDevices L_vkEnumeratePhysicalDevices asm("vkEnumeratePhysicalDevices");
extern PFN_vkGetDeviceQueue L_vkGetDeviceQueue asm("vkGetDeviceQueue");
extern PFN_vkGetPhysicalDeviceProperties L_vkGetPhysicalDeviceProperties asm("vkGetPhysicalDeviceProperties");
extern PFN_vkGetPhysicalDeviceQueueFamilyProperties L_vkGetPhysicalDeviceQueueFamilyProperties asm("vkGetPhysicalDeviceQueueFamilyProperties");
extern PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR L_vkGetPhysicalDeviceSurfaceCapabilitiesKHR asm("vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
extern PFN_vkGetPhysicalDeviceSurfaceFormatsKHR L_vkGetPhysicalDeviceSurfaceFormatsKHR asm("vkGetPhysicalDeviceSurfaceFormatsKHR");
extern PFN_vkGetSwapchainImagesKHR L_vkGetSwapchainImagesKHR asm("vkGetSwapchainImagesKHR");
extern PFN_vkQueuePresentKHR L_vkQueuePresentKHR asm("vkQueuePresentKHR");
extern PFN_vkQueueSubmit L_vkQueueSubmit asm("vkQueueSubmit");
extern PFN_vkResetCommandBuffer L_vkResetCommandBuffer asm("vkResetCommandBuffer");
extern PFN_vkResetFences L_vkResetFences asm("vkResetFences");
extern PFN_vkWaitForFences L_vkWaitForFences asm("vkWaitForFences");
// volk's own loaders (declared in volk.h, which this file does not include).
VkResult volkInitialize(void);
void volkLoadInstance(VkInstance instance);
void volkLoadDevice(VkDevice device);
}
#define vkAcquireNextImageKHR L_vkAcquireNextImageKHR
#define vkAllocateCommandBuffers L_vkAllocateCommandBuffers
#define vkBeginCommandBuffer L_vkBeginCommandBuffer
#define vkCmdBeginRenderPass L_vkCmdBeginRenderPass
#define vkCmdEndRenderPass L_vkCmdEndRenderPass
#define vkCreateAndroidSurfaceKHR L_vkCreateAndroidSurfaceKHR
#define vkCreateCommandPool L_vkCreateCommandPool
#define vkCreateDevice L_vkCreateDevice
#define vkCreateFence L_vkCreateFence
#define vkCreateFramebuffer L_vkCreateFramebuffer
#define vkCreateImageView L_vkCreateImageView
#define vkCreateInstance L_vkCreateInstance
#define vkCreateRenderPass L_vkCreateRenderPass
#define vkCreateSemaphore L_vkCreateSemaphore
#define vkCreateSwapchainKHR L_vkCreateSwapchainKHR
#define vkDestroyFramebuffer L_vkDestroyFramebuffer
#define vkDestroyImageView L_vkDestroyImageView
#define vkDestroyRenderPass L_vkDestroyRenderPass
#define vkDestroySurfaceKHR L_vkDestroySurfaceKHR
#define vkDestroySwapchainKHR L_vkDestroySwapchainKHR
#define vkDeviceWaitIdle L_vkDeviceWaitIdle
#define vkEndCommandBuffer L_vkEndCommandBuffer
#define vkEnumeratePhysicalDevices L_vkEnumeratePhysicalDevices
#define vkGetDeviceQueue L_vkGetDeviceQueue
#define vkGetPhysicalDeviceProperties L_vkGetPhysicalDeviceProperties
#define vkGetPhysicalDeviceQueueFamilyProperties L_vkGetPhysicalDeviceQueueFamilyProperties
#define vkGetPhysicalDeviceSurfaceCapabilitiesKHR L_vkGetPhysicalDeviceSurfaceCapabilitiesKHR
#define vkGetPhysicalDeviceSurfaceFormatsKHR L_vkGetPhysicalDeviceSurfaceFormatsKHR
#define vkGetSwapchainImagesKHR L_vkGetSwapchainImagesKHR
#define vkQueuePresentKHR L_vkQueuePresentKHR
#define vkQueueSubmit L_vkQueueSubmit
#define vkResetCommandBuffer L_vkResetCommandBuffer
#define vkResetFences L_vkResetFences
#define vkWaitForFences L_vkWaitForFences
#endif


#define LOG_TAG "Witcher2VK"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

static std::mutex g_vk_mutex;
static std::thread g_render_thread;
static std::atomic<bool> g_running{false};
static std::atomic<bool> g_swapchain_ready{false};
static std::atomic<int> g_fps{0};

static ANativeWindow* g_window = nullptr;
static VkInstance g_instance = VK_NULL_HANDLE;
static VkPhysicalDevice g_phys_device = VK_NULL_HANDLE;
static VkDevice g_device = VK_NULL_HANDLE;
static VkQueue g_graphics_queue = VK_NULL_HANDLE;
static uint32_t g_queue_family = 0;

static VkSurfaceKHR g_surface = VK_NULL_HANDLE;
static VkSwapchainKHR g_swapchain = VK_NULL_HANDLE;
static VkRenderPass g_render_pass = VK_NULL_HANDLE;
static VkCommandPool g_cmd_pool = VK_NULL_HANDLE;
static VkCommandBuffer g_cmd_buffer = VK_NULL_HANDLE;
static VkSemaphore g_img_avail_sem = VK_NULL_HANDLE;
static VkSemaphore g_render_done_sem = VK_NULL_HANDLE;
static VkFence g_in_flight_fence = VK_NULL_HANDLE;
static VkExtent2D g_extent{1280, 720};

static std::vector<VkImageView> g_image_views;
static std::vector<VkFramebuffer> g_framebuffers;
static std::string g_gpu_name = "Adreno (TM) 640";

static void CleanupSwapchain() {
    g_swapchain_ready = false;
    if (g_device == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(g_device);

    for (auto fb : g_framebuffers) vkDestroyFramebuffer(g_device, fb, nullptr);
    g_framebuffers.clear();

    for (auto iv : g_image_views) vkDestroyImageView(g_device, iv, nullptr);
    g_image_views.clear();

    if (g_render_pass != VK_NULL_HANDLE) {
        vkDestroyRenderPass(g_device, g_render_pass, nullptr);
        g_render_pass = VK_NULL_HANDLE;
    }
    if (g_swapchain != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(g_device, g_swapchain, nullptr);
        g_swapchain = VK_NULL_HANDLE;
    }
    if (g_surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(g_instance, g_surface, nullptr);
        g_surface = VK_NULL_HANDLE;
    }
}

static bool InitCoreDevice() {
    if (g_device != VK_NULL_HANDLE) return true;
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
    // volk's globals hold the entry points; load them if nothing has yet.
    if (L_vkCreateInstance == nullptr) volkInitialize();
#endif

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "Witcher2AndroidPort";
    appInfo.applicationVersion = VK_MAKE_VERSION(0, 2, 0);
    appInfo.pEngineName = "REDengine-Xenos-VK";
    appInfo.apiVersion = VK_API_VERSION_1_1;

    const char* extensions[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };

    VkInstanceCreateInfo instInfo{};
    instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instInfo.pApplicationInfo = &appInfo;
    instInfo.enabledExtensionCount = 2;
    instInfo.ppEnabledExtensionNames = extensions;

    if (vkCreateInstance(&instInfo, nullptr, &g_instance) != VK_SUCCESS) return false;
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
    volkLoadInstance(g_instance);
#endif

    uint32_t gpuCount = 0;
    vkEnumeratePhysicalDevices(g_instance, &gpuCount, nullptr);
    if (gpuCount == 0) return false;
    uint32_t one = 1;
    vkEnumeratePhysicalDevices(g_instance, &one, &g_phys_device);

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_phys_device, &props);
    g_gpu_name = props.deviceName;

    uint32_t qCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys_device, &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> qProps(qCount);
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys_device, &qCount, qProps.data());
    for (uint32_t i = 0; i < qCount; ++i) {
        if (qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            g_queue_family = i;
            break;
        }
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qInfo{};
    qInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qInfo.queueFamilyIndex = g_queue_family;
    qInfo.queueCount = 1;
    qInfo.pQueuePriorities = &priority;

    const char* devExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo devInfo{};
    devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    devInfo.queueCreateInfoCount = 1;
    devInfo.pQueueCreateInfos = &qInfo;
    devInfo.enabledExtensionCount = 1;
    devInfo.ppEnabledExtensionNames = devExts;

    if (vkCreateDevice(g_phys_device, &devInfo, nullptr, &g_device) != VK_SUCCESS) return false;
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
    volkLoadDevice(g_device);
#endif
    vkGetDeviceQueue(g_device, g_queue_family, 0, &g_graphics_queue);

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = g_queue_family;
    vkCreateCommandPool(g_device, &poolInfo, nullptr, &g_cmd_pool);

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = g_cmd_pool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    vkAllocateCommandBuffers(g_device, &allocInfo, &g_cmd_buffer);

    VkSemaphoreCreateInfo semInfo{};
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    vkCreateSemaphore(g_device, &semInfo, nullptr, &g_img_avail_sem);
    vkCreateSemaphore(g_device, &semInfo, nullptr, &g_render_done_sem);

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(g_device, &fenceInfo, nullptr, &g_in_flight_fence);

    return true;
}

static bool InitSwapchainForWindow(ANativeWindow* window) {
    // tw2de (2026-12-07): every failure here used to be a bare "return false", so a
    // refused swapchain left the screen at the window background with nothing in the
    // log to say why. Each step now names itself and its VkResult.
    if (!InitCoreDevice()) { LOGI("legacy swapchain: device init failed"); return false; }
    if (window == nullptr) { LOGI("legacy swapchain: null window"); return false; }
    CleanupSwapchain();

    VkAndroidSurfaceCreateInfoKHR surfInfo{};
    surfInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surfInfo.window = window;
    VkResult vres = vkCreateAndroidSurfaceKHR(g_instance, &surfInfo, nullptr, &g_surface);
    if (vres != VK_SUCCESS) { LOGI("legacy swapchain: vkCreateAndroidSurfaceKHR failed 0x%X", vres); return false; }

    VkSurfaceCapabilitiesKHR caps{};
    vres = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys_device, g_surface, &caps);
    if (vres != VK_SUCCESS) { LOGI("legacy swapchain: surface capabilities failed 0x%X", vres); return false; }
    LOGI("legacy swapchain: caps extent=%ux%u minImageCount=%u maxImageCount=%u compositeAlpha=0x%X transform=0x%X window=%dx%d",
         caps.currentExtent.width, caps.currentExtent.height, caps.minImageCount, caps.maxImageCount,
         caps.supportedCompositeAlpha, caps.currentTransform,
         ANativeWindow_getWidth(window), ANativeWindow_getHeight(window));
    g_extent = caps.currentExtent;
    if (g_extent.width == 0xFFFFFFFF) {
        g_extent.width = static_cast<uint32_t>(ANativeWindow_getWidth(window));
        g_extent.height = static_cast<uint32_t>(ANativeWindow_getHeight(window));
    }
    if (g_extent.width == 0 || g_extent.height == 0) {
        LOGI("legacy swapchain: the surface has no size yet (%ux%u)", g_extent.width, g_extent.height);
        return false;
    }

    // Pick a format the surface actually reports instead of assuming one.
    uint32_t formatCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys_device, g_surface, &formatCount, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    if (formatCount > 0)
        vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys_device, g_surface, &formatCount, formats.data());
    VkFormat chosenFormat = VK_FORMAT_R8G8B8A8_UNORM;
    VkColorSpaceKHR chosenColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    bool formatFound = formatCount == 0;
    if (formatCount > 0) {
        chosenFormat = formats[0].format;
        chosenColorSpace = formats[0].colorSpace;
        for (const VkSurfaceFormatKHR& f : formats) {
            if (f.format == VK_FORMAT_R8G8B8A8_UNORM) { chosenFormat = f.format; chosenColorSpace = f.colorSpace; formatFound = true; break; }
        }
        if (!formatFound) {
            for (const VkSurfaceFormatKHR& f : formats) {
                if (f.format == VK_FORMAT_B8G8R8A8_UNORM) { chosenFormat = f.format; chosenColorSpace = f.colorSpace; formatFound = true; break; }
            }
        }
        LOGI("legacy swapchain: %u surface formats, chose 0x%X colorspace 0x%X", formatCount, chosenFormat, chosenColorSpace);
    }

    // Composite alpha must come from the supported set; INHERIT is not always in it.
    VkCompositeAlphaFlagBitsKHR chosenAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
            chosenAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        else if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR)
            chosenAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        else
            chosenAlpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
    }

    uint32_t imgCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) imgCount = caps.maxImageCount;

    VkSwapchainCreateInfoKHR scInfo{};
    scInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    scInfo.surface = g_surface;
    scInfo.minImageCount = imgCount;
    scInfo.imageFormat = chosenFormat;
    scInfo.imageColorSpace = chosenColorSpace;
    scInfo.imageExtent = g_extent;
    scInfo.imageArrayLayers = 1;
    scInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    scInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    scInfo.preTransform = caps.currentTransform;
    scInfo.compositeAlpha = chosenAlpha;
    scInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    scInfo.clipped = VK_TRUE;

    vres = vkCreateSwapchainKHR(g_device, &scInfo, nullptr, &g_swapchain);
    if (vres != VK_SUCCESS) {
        LOGI("legacy swapchain: vkCreateSwapchainKHR failed 0x%X (extent=%ux%u format=0x%X alpha=0x%X images=%u)",
             vres, g_extent.width, g_extent.height, chosenFormat, chosenAlpha, imgCount);
        return false;
    }

    VkAttachmentDescription colorAttachment{};
    colorAttachment.format = chosenFormat;
    colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAttachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkRenderPassCreateInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 1;
    rpInfo.pAttachments = &colorAttachment;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;

    vres = vkCreateRenderPass(g_device, &rpInfo, nullptr, &g_render_pass);
    if (vres != VK_SUCCESS) { LOGI("legacy swapchain: vkCreateRenderPass failed 0x%X", vres); return false; }

    uint32_t scImgCount = 0;
    vkGetSwapchainImagesKHR(g_device, g_swapchain, &scImgCount, nullptr);
    std::vector<VkImage> scImages(scImgCount);
    vkGetSwapchainImagesKHR(g_device, g_swapchain, &scImgCount, scImages.data());

    g_image_views.resize(scImgCount);
    g_framebuffers.resize(scImgCount);

    for (uint32_t i = 0; i < scImgCount; ++i) {
        VkImageViewCreateInfo ivInfo{};
        ivInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivInfo.image = scImages[i];
        ivInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivInfo.format = chosenFormat;
        ivInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivInfo.subresourceRange.levelCount = 1;
        ivInfo.subresourceRange.layerCount = 1;
        vres = vkCreateImageView(g_device, &ivInfo, nullptr, &g_image_views[i]);
        if (vres != VK_SUCCESS) LOGI("legacy swapchain: vkCreateImageView %u failed 0x%X", i, vres);

        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = g_render_pass;
        fbInfo.attachmentCount = 1;
        fbInfo.pAttachments = &g_image_views[i];
        fbInfo.width = g_extent.width;
        fbInfo.height = g_extent.height;
        fbInfo.layers = 1;
        vres = vkCreateFramebuffer(g_device, &fbInfo, nullptr, &g_framebuffers[i]);
        if (vres != VK_SUCCESS) LOGI("legacy swapchain: vkCreateFramebuffer %u failed 0x%X", i, vres);
    }

    g_swapchain_ready = true;
    LOGI("Vulkan 1.1 Swapchain initialized (%ux%u)", g_extent.width, g_extent.height);
    return true;
}

static void RenderLoop() {
    auto lastTime = std::chrono::steady_clock::now();
    int frames = 0;

    while (g_running) {
        std::unique_lock<std::mutex> lock(g_vk_mutex);
        if (!g_swapchain_ready || g_swapchain == VK_NULL_HANDLE) {
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }

        vkWaitForFences(g_device, 1, &g_in_flight_fence, VK_TRUE, UINT64_MAX);
        uint32_t imageIndex = 0;
        VkResult res = vkAcquireNextImageKHR(g_device, g_swapchain, UINT64_MAX, g_img_avail_sem, VK_NULL_HANDLE, &imageIndex);
        if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }

        vkResetFences(g_device, 1, &g_in_flight_fence);
        vkResetCommandBuffer(g_cmd_buffer, 0);

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        vkBeginCommandBuffer(g_cmd_buffer, &beginInfo);

        // لون خلفية قرمزي داكن (The Witcher Crimson) لتأكيد عمل حلقة تصيير Vulkan Swapchain
        VkClearValue clearColor{{{0.11f, 0.02f, 0.02f, 1.0f}}};
        VkRenderPassBeginInfo rpBegin{};
        rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpBegin.renderPass = g_render_pass;
        rpBegin.framebuffer = g_framebuffers[imageIndex];
        rpBegin.renderArea.extent = g_extent;
        rpBegin.clearValueCount = 1;
        rpBegin.pClearValues = &clearColor;

        vkCmdBeginRenderPass(g_cmd_buffer, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdEndRenderPass(g_cmd_buffer);
        vkEndCommandBuffer(g_cmd_buffer);

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.waitSemaphoreCount = 1;
        submitInfo.pWaitSemaphores = &g_img_avail_sem;
        submitInfo.pWaitDstStageMask = &waitStage;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &g_cmd_buffer;
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = &g_render_done_sem;

        vkQueueSubmit(g_graphics_queue, 1, &submitInfo, g_in_flight_fence);

        VkPresentInfoKHR presentInfo{};
        presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        presentInfo.waitSemaphoreCount = 1;
        presentInfo.pWaitSemaphores = &g_render_done_sem;
        presentInfo.swapchainCount = 1;
        presentInfo.pSwapchains = &g_swapchain;
        presentInfo.pImageIndices = &imageIndex;
        vkQueuePresentKHR(g_graphics_queue, &presentInfo);

        frames++;
        auto now = std::chrono::steady_clock::now();
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTime).count();
        if (elapsedMs >= 500) {
            g_fps = static_cast<int>((frames * 1000) / elapsedMs);
            frames = 0;
            lastTime = now;
        }
    }
}

void VkRenderer::AttachWindow(ANativeWindow* window) {
    std::lock_guard<std::mutex> lock(g_vk_mutex);
    g_window = window;
    InitSwapchainForWindow(g_window);
    if (!g_running) {
        g_running = true;
        g_render_thread = std::thread(RenderLoop);
    }
}

void VkRenderer::DetachWindow() {
    std::lock_guard<std::mutex> lock(g_vk_mutex);
    CleanupSwapchain();
    g_window = nullptr;
}

std::string VkRenderer::GetGpuName() {
    return g_gpu_name;
}

bool VkRenderer::IsSwapchainActive() {
    return g_swapchain_ready.load();
}

int VkRenderer::GetCurrentFps() {
    return g_fps.load();
}
