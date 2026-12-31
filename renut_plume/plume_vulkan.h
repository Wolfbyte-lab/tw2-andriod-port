//
// plume
//
// Copyright (c) 2024 renderbag and contributors. All rights reserved.
// Licensed under the MIT license. See LICENSE file for details.
//

#pragma once

#include "plume_render_interface.h"

#include "../src/tw2_perf_round2.h"  // tw2de: swapchain image-count request (no ratchet)

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>

#if defined(__SWITCH__)
#ifndef VK_USE_PLATFORM_VI_NN
#define VK_USE_PLATFORM_VI_NN
#endif
#include <switch.h>
#elif defined(_WIN32)
#define VK_USE_PLATFORM_WIN32_KHR
#elif defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR
#elif defined(__linux__) && !defined(PLUME_SDL_VULKAN_ENABLED)
#define VK_USE_PLATFORM_XLIB_KHR
#elif defined(__APPLE__)
#define VK_USE_PLATFORM_METAL_EXT
#include "plume_apple.h"
#endif

// For VK_KHR_portability_subset
#define VK_ENABLE_BETA_EXTENSIONS

#if defined(__SWITCH__)
#include "plume_volk_names.h"
#endif
#include <volk.h>

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#endif

#include "plume_vma_names.h"
#include <vk_mem_alloc.h>

#ifdef __clang__
#pragma clang diagnostic pop
#endif

#if defined(__SWITCH__)
struct LsfgNxRuntime;
#endif

namespace plume {
    struct VulkanCommandQueue;
    struct VulkanDevice;
    struct VulkanInterface;
    struct VulkanPool;
    struct VulkanQueue;

    struct VulkanBuffer : RenderBuffer {
        VkBuffer vk = VK_NULL_HANDLE;
        VulkanDevice *device = nullptr;
        VulkanPool *pool = nullptr;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VmaAllocationInfo allocationInfo = {};
        RenderBufferDesc desc;
        RenderBarrierStages barrierStages = RenderBarrierStage::NONE;
        // Access declared by the last barrier (unknown at creation: assume it may have been written).
        RenderBufferAccessBits barrierAccess = RenderBufferAccess::READ | RenderBufferAccess::WRITE;
        bool barrierAccessValid = false;  // work792 bufbar census: first declaration unknown

        VulkanBuffer() = default;
        VulkanBuffer(VulkanDevice *device, VulkanPool *pool, const RenderBufferDesc &desc);
        ~VulkanBuffer() override;
        void *map(uint32_t subresource, const RenderRange *readRange) override;
        void unmap(uint32_t subresource, const RenderRange *writtenRange) override;
        std::unique_ptr<RenderBufferFormattedView> createBufferFormattedView(RenderFormat format) override;
        void setName(const std::string &name) override;
        uint64_t getDeviceAddress() const override;
    };

    struct VulkanBufferFormattedView : RenderBufferFormattedView {
        VkBufferView vk = VK_NULL_HANDLE;
        VulkanBuffer *buffer = nullptr;

        VulkanBufferFormattedView(VulkanBuffer *buffer, RenderFormat format);
        ~VulkanBufferFormattedView() override;
    };

    struct VulkanTexture : RenderTexture {
        VkImage vk = VK_NULL_HANDLE;
        VkImageView imageView = VK_NULL_HANDLE;
        // tw2de (2026-12-23, batch 5a G3): createImageView failed; TextureCreated
        // (backend.cpp) reports the texture as not created instead of letting a
        // null image view reach descriptors through a non-null object.
        bool imageViewFailed = false;
        VkFormat imageFormat = VK_FORMAT_UNDEFINED;
        VkImageSubresourceRange imageSubresourceRange = {};
        VulkanDevice *device = nullptr;
        VulkanPool *pool = nullptr;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VmaAllocationInfo allocationInfo = {};
        RenderTextureLayout textureLayout = RenderTextureLayout::UNKNOWN;
        RenderBarrierStages barrierStages = RenderBarrierStage::NONE;
        // work733: discardTexture declared this texture's contents
        // undefined while it was not the bound framebuffer's
        // attachment; the next pass begun on it loads DONT_CARE.
        // Mutated at record time exactly like textureLayout above
        // (one recording thread per texture), and invalidated by
        // recorded copies/resolves/read barriers (plume_vulkan.cpp).
        bool discardPending = false;
        // work1027b: resource-attached pass-census state (opaque
        // Tw2PcTex* owned by g_tw2_pc_tex in plume_vulkan.cpp).
        // Translators keep tracking state on the resource itself
        // (DXVK/Zink class) instead of hashing the resource pointer
        // on every barrier/begin/copy touch (~400 hash finds/swap
        // here). Set/cleared only under the census mutex; cleared
        // in Tw2PassCensusDestroy before the map node is erased,
        // and a fresh texture object starts null, so address reuse
        // cannot alias a dead state. Log-only either way.
        mutable void *tw2PassCensusState = nullptr;
        bool ownership = false;
        RenderTextureDesc desc;

        VulkanTexture() = default;
        VulkanTexture(VulkanDevice *device, VulkanPool *pool, const RenderTextureDesc &desc);
        VulkanTexture(VulkanDevice *device, VkImage image);
        ~VulkanTexture() override;
        void createImageView(VkFormat format);
        std::unique_ptr<RenderTextureView> createTextureView(const RenderTextureViewDesc &desc) const override;
        void setName(const std::string &name) override;
        void fillSubresourceRange();
    };

    struct VulkanTextureView : RenderTextureView {
        VkImageView vk = VK_NULL_HANDLE;
        const VulkanTexture *texture = nullptr;
        RenderTextureViewDesc desc;

        VulkanTextureView(const VulkanTexture *texture, const RenderTextureViewDesc &desc);
        ~VulkanTextureView() override;
    };

    struct VulkanAccelerationStructure : RenderAccelerationStructure {
        VkAccelerationStructureKHR vk = VK_NULL_HANDLE;
        VulkanDevice *device = nullptr;
        RenderAccelerationStructureType type = RenderAccelerationStructureType::UNKNOWN;

        VulkanAccelerationStructure(VulkanDevice *device, const RenderAccelerationStructureDesc &desc);
        ~VulkanAccelerationStructure() override;
    };

    struct VulkanDescriptorSetLayout {
        VkDescriptorSetLayout vk = VK_NULL_HANDLE;
        std::vector<VkDescriptorSetLayoutBinding> setBindings;
        std::vector<uint32_t> descriptorIndexBases;
        std::vector<uint32_t> descriptorBindingIndices;
        VulkanDevice *device = nullptr;

        VulkanDescriptorSetLayout(VulkanDevice *device, const RenderDescriptorSetDesc &descriptorSetDesc);
        ~VulkanDescriptorSetLayout();
    };

    struct VulkanPipelineLayout : RenderPipelineLayout {
        VkPipelineLayout vk = VK_NULL_HANDLE;
        std::vector<VkPushConstantRange> pushConstantRanges;
        std::vector<VulkanDescriptorSetLayout *> descriptorSetLayouts;
        VulkanDevice *device = nullptr;

        VulkanPipelineLayout(VulkanDevice *device, const RenderPipelineLayoutDesc &desc);
        ~VulkanPipelineLayout() override;
    };

    struct VulkanShader : RenderShader {
        VkShaderModule vk = VK_NULL_HANDLE;
        std::string entryPointName;
        VulkanDevice *device = nullptr;
        RenderShaderFormat format = RenderShaderFormat::UNKNOWN;

        VulkanShader(VulkanDevice *device, const void *data, uint64_t size, const char *entryPointName, RenderShaderFormat format);
        ~VulkanShader() override;
        virtual void setName(const std::string &name) override;
    };

    struct VulkanSampler : RenderSampler {
        VkSampler vk = VK_NULL_HANDLE;
        VulkanDevice *device = nullptr;

        VulkanSampler(VulkanDevice *device, const RenderSamplerDesc &desc);
        ~VulkanSampler();
    };

    struct VulkanPipeline : RenderPipeline {
        enum class Type {
            Unknown,
            Compute,
            Graphics,
            Raytracing
        };

        VulkanDevice *device = nullptr;
        Type type = Type::Unknown;

        VulkanPipeline(VulkanDevice *device, Type type);
        virtual ~VulkanPipeline() override;
    };

    struct VulkanComputePipeline : VulkanPipeline {
        VkPipeline vk = VK_NULL_HANDLE;
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;

        VulkanComputePipeline(VulkanDevice *device, const RenderComputePipelineDesc &desc);
        ~VulkanComputePipeline() override;
        void setName(const std::string &name) override;
        RenderPipelineProgram getProgram(const std::string &name) const override;
    };

    struct VulkanGraphicsPipeline : VulkanPipeline {
        VkPipeline vk = VK_NULL_HANDLE;
        VkRenderPass renderPass = VK_NULL_HANDLE;
        bool dynamicDepthBias = false;
        uint32_t census775Flags = 0;  // work775 census, log-only
        // work774 census (log-only): which attachments a draw with this
        // pipeline can access. Bit i: renderTargetBlend[i] write mask
        // nonzero (i < renderTargetCount). Depth access: depth test
        // that reads or writes, or stencil test enabled.
        uint32_t census774ColorWriteMask = 0;
        bool census774DepthAccess = false;
        bool stencilEnabled = false;  // work768 census: desc copy for pass classification
        // work744 LRZ census (log-only): depth-compare direction of
        // this pipeline. 0 neutral (test off / ALWAYS / NEVER /
        // EQUAL / NOT_EQUAL), 1 less-family, 2 greater-family.
        uint8_t tw2DepthDir = 0;
        bool tw2DepthWrite = false;

        VulkanGraphicsPipeline(VulkanDevice *device, const RenderGraphicsPipelineDesc &desc);
        ~VulkanGraphicsPipeline() override;
        void setName(const std::string &name) override;
        RenderPipelineProgram getProgram(const std::string &name) const override;
        static VkRenderPass createRenderPass(VulkanDevice *device, const VkFormat *renderTargetFormat, uint32_t renderTargetCount, VkFormat depthTargetFormat, VkSampleCountFlagBits sampleCount);
    };

    struct VulkanRaytracingPipeline : VulkanPipeline {
        VkPipeline vk = VK_NULL_HANDLE;
        std::unordered_map<std::string, RenderPipelineProgram> nameProgramMap;
        uint32_t groupCount = 0;
        uint32_t descriptorSetCount = 0;

        VulkanRaytracingPipeline(VulkanDevice *device, const RenderRaytracingPipelineDesc &desc, const RenderPipeline *previousPipeline);
        ~VulkanRaytracingPipeline() override;
        void setName(const std::string &name) override;
        RenderPipelineProgram getProgram(const std::string &name) const override;
    };

    struct VulkanDescriptorSet : RenderDescriptorSet {
        VkDescriptorSet vk = VK_NULL_HANDLE;
        VulkanDescriptorSetLayout *setLayout = nullptr;
        VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
        VulkanDevice *device = nullptr;
        // work1026b: descriptor-write generation. Bumped after every
        // vkUpdateDescriptorSets on this set (the only two sites are
        // setDescriptor/setDescriptors below); seeded from a global
        // serial in the constructor so a recycled address/handle can
        // never alias a previous set's generation. Atomic because
        // writes happen on the render thread while binds are recorded
        // on the record worker: a write racing a queued bind only
        // ever makes the generation differ (bind re-emits), never
        // falsely match.
        std::atomic<uint64_t> tw2WriteGen{0};

        VulkanDescriptorSet(VulkanDevice *device, const RenderDescriptorSetDesc &desc);
        ~VulkanDescriptorSet() override;
        void setBuffer(uint32_t descriptorIndex, const RenderBuffer *buffer, uint64_t bufferSize, const RenderBufferStructuredView *bufferStructuredView, const RenderBufferFormattedView *bufferFormattedView) override;
        void setTexture(uint32_t descriptorIndex, const RenderTexture *texture, RenderTextureLayout textureLayout, const RenderTextureView *textureView) override;
        void setSampler(uint32_t descriptorIndex, const RenderSampler *sampler) override;
        void setAccelerationStructure(uint32_t descriptorIndex, const RenderAccelerationStructure *accelerationStructure) override;
        void setDescriptors(const RenderDescriptorWrite *writes, uint32_t count) override;  // tw2de: one vkUpdateDescriptorSets
        void setDescriptor(uint32_t descriptorIndex, const VkDescriptorBufferInfo *bufferInfo, const VkDescriptorImageInfo *imageInfo, const VkBufferView *texelBufferView, void *pNext);
        static VkDescriptorPool createDescriptorPool(VulkanDevice *device, const std::unordered_map<VkDescriptorType, uint32_t> &typeCounts, bool lastRangeIsBoundless);
    };

    struct VulkanSwapChain : RenderSwapChain {
        // desc.textureCount is the ACTUAL image count (the clamped
        // request until the first successful resize, the retrieved
        // count after it) -- getTextureCount() and textures[] follow
        // it. imageCounts.requested is the count asked for at every
        // resize and is never overwritten by a retrieved count, so
        // rebuilds cannot ratchet minImageCount up (572: 4 -> 6 -> 11).
        RenderSwapChainDesc desc;
        tw2_perf_round2::SwapchainImageCounts imageCounts;
        VkSwapchainKHR vk = VK_NULL_HANDLE;
        VulkanCommandQueue *commandQueue = nullptr;
        VkSurfaceKHR surface = VK_NULL_HANDLE;
#if defined(__APPLE__) && !defined(__SWITCH__)
        std::unique_ptr<CocoaWindow> windowWrapper;
#endif
        uint64_t presentCount = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        // work872: the window size resize() last acted on, before the
        // surface-capability clamp overwrote width/height. needsResize()
        // compares the window against this, not the clamped extent:
        // while the clamp bites, window != clamped forever and the
        // swapchain was recreated every frame.
        uint32_t requestedWidth = 0;
        uint32_t requestedHeight = 0;
        VkSwapchainCreateInfoKHR createInfo = {};
        VkSurfaceFormatKHR pickedSurfaceFormat = {};
        VkPresentModeKHR createdPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        VkPresentModeKHR requiredPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        VkCompositeAlphaFlagBitsKHR pickedAlphaFlag = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        std::vector<VulkanTexture> textures;
        uint64_t currentPresentId = 0;
        bool immediatePresentModeSupported = false;
        uint32_t maxFrameLatency = 0;
#if defined(__SWITCH__)
        LsfgNxRuntime *frameGenerationRuntime = nullptr;
        bool frameGenerationCompatible = false;
        bool frameGenerationInitAttempted = false;
#endif
        bool mailboxPresentModeSupported = false;
        // tw2de (2026-12-16): setRenderWindow stores the window that replaced the one this swapchain was built for, and
        // resize() rebuilds the VkSurfaceKHR from it. Until then nothing may ask the old window anything: it is gone.
        RenderWindow pendingWindow = {};
        bool windowChanged = false;

        VulkanSwapChain(VulkanCommandQueue *commandQueue, const RenderSwapChainDesc &desc);
        ~VulkanSwapChain() override;
        bool present(uint32_t textureIndex, RenderCommandSemaphore **waitSemaphores, uint32_t waitSemaphoreCount) override;
        void wait() override;
        bool resize() override;
        bool needsResize() const override;
        void setVsyncEnabled(bool vsyncEnabled) override;
        bool isVsyncEnabled() const override;
        uint32_t getWidth() const override;
        uint32_t getHeight() const override;
        RenderTexture *getTexture(uint32_t textureIndex) override;
        uint32_t getTextureCount() const override;
        bool acquireTexture(RenderCommandSemaphore *signalSemaphore, uint32_t *textureIndex) override;
        RenderWindow getWindow() const override;
        void setRenderWindow(RenderWindow window) override;
        bool isEmpty() const override;
        // tw2de (2026-12-08): the format the images have (plume_vulkan.cpp's fallback when the window does not offer the
        // requested one).
        RenderFormat getFormat() const override { return desc.format; }
        uint32_t getRefreshRate() const override;
        void getWindowSize(uint32_t &dstWidth, uint32_t &dstHeight) const;
        void releaseSwapChain();
        void releaseImageViews();
#if defined(__SWITCH__)
        void releaseFrameGeneration();
#endif
    };

    struct VulkanFramebuffer : RenderFramebuffer {
        VulkanDevice *device = nullptr;
        VkFramebuffer vk = VK_NULL_HANDLE;
        VkRenderPass renderPass = VK_NULL_HANDLE;
        std::vector<const VulkanTexture *> colorAttachments;
        const VulkanTexture *depthAttachment = nullptr;
        std::unique_ptr<VulkanTextureView> depthAttachmentView = nullptr;
        bool depthAttachmentReadOnly = false;
        uint32_t width = 0;
        uint32_t height = 0;
        // tw2de perf beyond 576 (clear-load): base attachment
        // descriptions (colours in order, depth last) kept so a
        // variant pass can copy them and flip only the loadOp of
        // attachments a full-framebuffer clear is about to overwrite.
        // Variants are cached per cleared-attachment mask (colour bit
        // i, depth bit 31) and created lazily on the recording thread
        // (plume already assumes one recording thread per texture:
        // barriers mutate textureLayout unsynchronised).
        std::vector<VkAttachmentDescription> attachmentDescs;
        // work733: variant key over the four load/store masks
        // (clear / none / discard-load / discard-store; colour bit
        // i, depth bit 31 in each). Was clear|none<<32 (work689).
        struct VariantKey {
            uint32_t clear = 0, none = 0, discard = 0, storeDiscard = 0;
            // work861: which depth/stencil aspects a deferred depth
            // clear actually clears (1 depth, 2 stencil); the other
            // aspect keeps its base LOAD instead of being cleared.
            uint32_t depthClearAspects = 0;
            bool operator==(const VariantKey &o) const {
                return clear == o.clear && none == o.none && discard == o.discard &&
                       storeDiscard == o.storeDiscard &&
                       depthClearAspects == o.depthClearAspects;
            }
        };
        struct VariantKeyHash {
            size_t operator()(const VariantKey &k) const {
                uint64_t h = uint64_t(k.clear) | (uint64_t(k.none) << 32);
                h ^= (uint64_t(k.discard) | (uint64_t(k.storeDiscard) << 32)) *
                     0x9E3779B97F4A7C15ull;
                h ^= uint64_t(k.depthClearAspects) * 0xBF58476D1CE4E5B9ull;  // work861
                return size_t(h ^ (h >> 32));
            }
        };
        mutable std::unordered_map<VariantKey, VkRenderPass, VariantKeyHash> clearLoadPasses;

        VulkanFramebuffer(VulkanDevice *device, const RenderFramebufferDesc &desc);
        ~VulkanFramebuffer() override;
        uint32_t getWidth() const override;
        uint32_t getHeight() const override;
        bool contains(const VulkanTexture *attachment) const;
        // Compatible variant of renderPass with loadOp CLEAR on the
        // clear-masked attachments, loadOp/storeOp NONE_EXT on the
        // none-masked ones (work689 preserveAttachment: bound but
        // write-masked off, contents preserved), loadOp DONT_CARE
        // on the discard-masked ones and storeOp DONT_CARE on the
        // store-discard-masked ones (work733), LOAD/STORE elsewhere
        // exactly as base. Masks arrive resolved (precedence in
        // src/tw2_loadstore733.h). VK_NULL_HANDLE on creation
        // failure (caller falls back to the base pass).
        VkRenderPass clearLoadRenderPass(uint32_t clearMask, uint32_t noneMask = 0,
                                         uint32_t discardMask = 0,
                                         uint32_t storeDiscardMask = 0,
                                         uint32_t depthClearAspects = 3) const;
    };

    struct VulkanQueryPool : RenderQueryPool {
        VulkanDevice *device = nullptr;
        std::vector<uint64_t> results;
        VkQueryPool vk = VK_NULL_HANDLE;
        // work1001: graphics-family timestampValidBits, latched at
        // creation; results are masked to it before conversion (an
        // unmasked read is undefined in the high bits). 0 = the
        // family cannot timestamp; queryResults then reports nothing.
        uint32_t timestampValidBits = 0;

        VulkanQueryPool(VulkanDevice *device, uint32_t queryCount);
        virtual ~VulkanQueryPool() override;
        virtual void queryResults() override;
        virtual const uint64_t *getResults() const override;
        virtual uint32_t getCount() const override;
        virtual bool queryResults(uint32_t count) override;  // tw2de (package 28b)
        virtual bool partialResults() const override { return true; }
    };

    struct VulkanCommandList : RenderCommandList {
        VkCommandBuffer vk = VK_NULL_HANDLE;
        VkCommandPool commandPool = VK_NULL_HANDLE;
        VulkanCommandQueue *queue = nullptr;
        const VulkanFramebuffer *targetFramebuffer = nullptr;
        // tw2de perf beyond 576 (clear-load): full-framebuffer clears
        // recorded before the pass begins, deferred into the begin as
        // loadOp CLEAR (see src/tw2_clear_load.h). Mask bits as in
        // VulkanFramebuffer::clearLoadPasses; values indexed by
        // attachment (colours, then depth). Flushed by
        // checkActiveRenderPass (draw/clear) or endActiveRenderPass
        // (barrier/copy/target switch/end), whichever comes first, so
        // recording order against every other op is unchanged.
        // mandate1231e: barrier/copy/resolve work disjoint from this
        // framebuffer's attachments no longer flushes it (the clear
        // writes only those attachments); touching work still does.
        uint32_t pendingClearMask = 0;
        VkClearValue pendingClearValues[17] = {};
        // work861: aspects of the pending deferred depth clear
        // (1 depth, 2 stencil), valid while pendingClearMask has
        // the depth bit; merged per aspect on repeat clears.
        uint32_t pendingDepthClearAspects = 0;
        // work689: attachments the next begun pass must neither load
        // nor store (preserveAttachment). Same bit layout as
        // pendingClearMask; a clear bit wins over a none bit. Dropped
        // by endActiveRenderPass/begin/end if no pass begins, so it
        // can never leak into a later pass that writes the image.
        uint32_t pendingNoneMask = 0;
        // work733: attachments of the bound framebuffer declared
        // discardTexture (loadOp DONT_CARE) / discardStoreAttachment
        // (storeOp DONT_CARE) for the next begun pass. Same bit
        // layout and lifetime as pendingNoneMask: dropped by
        // endActiveRenderPass/begin/end if no pass begins, so they
        // can never leak into a later pass that reads the image.
        uint32_t pendingDiscardMask = 0;
        uint32_t pendingStoreDiscardMask = 0;
        // work733: the single scissor set since this framebuffer was
        // bound (invalidated by setFramebuffer to a different target
        // and by begin/end, so a stale scissor never tightens a
        // pass it was not set for), and the render area the active
        // pass actually began with. A scissor expansion or clear
        // rect outside the active area ends the pass first.
        bool scissorValid = false;
        VkRect2D boundScissorRect = {};
        bool activeRenderAreaTightened = false;
        VkRect2D activeRenderArea = {};
        // work733: checkActiveRenderPass is being called from
        // endActiveRenderPass to flush a deferred clear; no draw
        // will be recorded into that pass, so untouched attachments
        // may go NONE instead of LOAD+STORE.
        bool clearOnlyFlush = false;
        const VulkanPipelineLayout *activeComputePipelineLayout = nullptr;
        const VulkanPipelineLayout *activeGraphicsPipelineLayout = nullptr;
        const VulkanPipelineLayout *activeRaytracingPipelineLayout = nullptr;
        VkRenderPass activeRenderPass = VK_NULL_HANDLE;
        uint32_t census775BoundFlags = 0;  // work775 census, log-only
        bool census775BoundValid = false;
        // work774 census (log-only, [deadattach774]): per-pass
        // attachment-access tracking. Armed at pass begin in
        // checkActiveRenderPass, classified at endActiveRenderPass.
        // No recording decision reads any of this.
        bool census774Active = false;
        uint32_t census774ColorCount = 0;
        bool census774HasDepth = false;
        uint64_t census774ColorBytes[8] = {};
        uint64_t census774DepthBytes = 0;
        uint64_t census774Area = 0;
        uint32_t census774ClearColorMask = 0;
        bool census774ClearDepth = false;
        uint32_t census774NoneColorMask = 0;
        bool census774NoneDepth = false;
        uint32_t census774DiscardColorMask = 0;       // work792
        bool census774DiscardDepth = false;
        uint32_t census774StoreDiscardColorMask = 0;
        bool census774StoreDiscardDepth = false;
        uint32_t census774WrittenColorMask = 0;
        bool census774DepthAccessed = false;
        uint32_t census774Draws = 0;
        uint32_t census774SubsetChanges = 0;
        uint32_t census774LastAccess = 0;
        bool census774LastAccessValid = false;
        uint32_t census774BoundColorMask = 0;
        bool census774BoundDepthAccess = false;
        bool census774BoundValid = false;

        // work768 stencil census state (log-only; see plume_vulkan.cpp).
        bool census768BoundStencil = false;
        bool census768PassDepthStencil = false;
        bool census768PassStencilClear = false;
        bool census768StencilClearPending = false;
        uint64_t census768PassArea = 0;
        uint32_t census768PassDraws = 0;
        uint32_t census768PassStencilDraws = 0;
        // work744 LRZ census state for the active pass (log-only).
        uint8_t tw2LrzBoundDir = 0;
        bool tw2LrzBoundWrite = false;
        uint8_t tw2LrzPassDir = 0;
        bool tw2LrzPassFlipped = false;
        bool tw2LrzPassDepthResume = false;  // work864 census: depth LOAD resume (LRZ-less on pre-a650)

        // work1001 frame timeline GPU leg (log-only): this list's own
        // 2-query timestamp pool, reset+TOP at begin(), BOTTOM at
        // end(), read late at the next begin() (after the slot fence,
        // no WAIT bit; NOT_READY is counted, never waited on).
        // tlState: 0 unprobed, 1 ready, 2 disabled (no valid bits /
        // pool creation failed / census escape).
        VkQueryPool tlPool = VK_NULL_HANDLE;
        uint32_t tlValidBits = 0;
        float tlPeriodNs = 0.0f;
        int tlState = 0;
        bool tlPending = false;      // submitted, not yet read
        bool tlRecording = false;    // begin() wrote the TOP stamp
        uint64_t tlFrameId = 0;      // frame current at submit

        // Redundant state filtering. Vulkan state lives until the command buffer is reset, so a
        // bind that repeats what is already bound only costs driver time (on NVK, binding the same
        // pipeline again re-copies and re-emits its whole state). Reset by begin().
        static constexpr uint32_t MaxCachedVertexBuffers = 16;
        VkPipeline boundGraphicsPipeline = VK_NULL_HANDLE;
        VkPipeline boundComputePipeline = VK_NULL_HANDLE;
        VkBuffer boundIndexBuffer = VK_NULL_HANDLE;
        VkDeviceSize boundIndexOffset = 0;
        VkIndexType boundIndexType = VK_INDEX_TYPE_MAX_ENUM;
        bool indexBufferBound = false;
        VkBuffer boundVertexBuffers[MaxCachedVertexBuffers] = {};
        VkDeviceSize boundVertexOffsets[MaxCachedVertexBuffers] = {};
        uint32_t boundVertexBufferMask = 0;
        VkViewport boundViewport = {};
        bool viewportBound = false;
        // work1023b: how many leading viewports/scissors are known
        // to hold boundViewport/boundScissor (replicated sets); a
        // replicated set wider than this must still record.
        uint32_t boundViewportCount = 0;
        VkRect2D boundScissor = {};
        bool scissorBound = false;
        uint32_t boundScissorCount = 0;
        float boundDepthBias[3] = {};
        bool depthBiasBound = false;
        // work1023b: plain per-list state-cache counters (classes:
        // pipeline/index/vertex/viewport/scissor/depth-bias),
        // flushed to globals at end()/begin()/destruction so the
        // bind path pays no atomic per call.
        uint32_t stateCacheSkips[6] = {};
        uint32_t stateCacheEmits[6] = {};
        // work1026b: descriptor-set bind cache, the class work1023b
        // deliberately left unfiltered because a rebind-after-write
        // is load-bearing. A rebind with NO intervening write is a
        // pure repeat, though: same set, same pipeline layout, same
        // dynamic offsets and the set's write generation unchanged
        // since this list last bound it records identical state.
        // Any write bumps the generation and forces the rebind, so
        // the Turnip CP_LOAD_STATE6 invalidation path is preserved
        // exactly when contents changed. A bind under a different
        // layout clears that bind point's entries (Vulkan disturbs
        // incompatible set bindings on layout change). Indices >= 8
        // and >4 dynamic offsets are never cached. Graphics and
        // compute bind points cache independently; raytracing is
        // not cached. Cleared by resetStateCache() at begin().
        struct Tw2DescBindEntry {
            const VulkanDescriptorSet *set = nullptr;
            VkDescriptorSet vk = VK_NULL_HANDLE;
            VkPipelineLayout layout = VK_NULL_HANDLE;
            uint64_t writeGen = 0;
            uint32_t dynamicOffsets[4] = {};
            uint32_t dynamicCount = 0;
            bool valid = false;
        };
        Tw2DescBindEntry descBindCache[2][8] = {};  // [graphics, compute]
        VkPipelineLayout descBindLayout[2] = {};
        uint32_t descBindSkips = 0, descBindEmits = 0;
        // work1026b: stencil reference is the other unfiltered
        // dynamic state; a recorded graphics pipeline bind clobbers
        // it (no plume pipeline makes it dynamic), so that path
        // invalidates this. A skipped pipeline bind changes nothing.
        uint32_t boundStencilReference = 0;
        bool stencilReferenceBound = false;
        uint32_t stencilRefSkips = 0, stencilRefEmits = 0;
        // work1026b helpers (plume_vulkan.cpp): true = this exact
        // bind is already recorded on this list, skip recording it.
        bool tw2DescBindCached(VkPipelineBindPoint bindPoint,
                               const VulkanPipelineLayout *layout,
                               const VulkanDescriptorSet *set,
                               uint32_t setIndex,
                               const uint32_t *dynamicOffsets,
                               uint32_t dynamicCount,
                               bool countSkip = true);
        void tw2DescBindNote(VkPipelineBindPoint bindPoint,
                             const VulkanPipelineLayout *layout,
                             const VulkanDescriptorSet *set,
                             uint32_t setIndex,
                             const uint32_t *dynamicOffsets,
                             uint32_t dynamicCount);
        // work1024b: plain per-list draw counters (vk-draw totals +
        // LRZ census), flushed to the globals at pass end / end() /
        // begin() / destruction so the draw path pays no atomic
        // fetch_add per counter per draw (was 6-10). Log-only
        // totals; no recording decision reads them.
        uint64_t dcVkDraws = 0, dcVkVertices = 0, dcVkEmpty = 0;
        uint64_t dcVkIndexed = 0, dcVkIndices = 0, dcVkIndexedEmpty = 0;
        uint64_t dcLrzDraws = 0, dcLrzLess = 0, dcLrzGreater = 0;
        uint64_t dcLrzNeutral = 0, dcLrzWrite = 0, dcLrzResume = 0;
        uint64_t dcLrzFlips = 0, dcLrzAfterFlip = 0;

        // Scratch storage for the hot paths (instead of thread_local vectors, which cost a TLS
        // lookup per access; a command list is only recorded by one thread at a time).
        std::vector<VkBufferMemoryBarrier> scratchBufferBarriers;
        std::vector<VkImageMemoryBarrier> scratchImageBarriers;

        VulkanCommandList(VulkanCommandQueue *queue);
        ~VulkanCommandList() override;
        void begin() override;
        void end() override;
        void barriers(RenderBarrierStages stages, const RenderBufferBarrier *bufferBarriers, uint32_t bufferBarriersCount, const RenderTextureBarrier *textureBarriers, uint32_t textureBarriersCount) override;
        void dispatch(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) override;
        void traceRays(uint32_t width, uint32_t height, uint32_t depth, RenderBufferReference shaderBindingTable, const RenderShaderBindingGroupsInfo &shaderBindingGroupsInfo) override;
        void drawInstanced(uint32_t vertexCountPerInstance, uint32_t instanceCount, uint32_t startVertexLocation, uint32_t startInstanceLocation) override;
        void drawIndexedInstanced(uint32_t indexCountPerInstance, uint32_t instanceCount, uint32_t startIndexLocation, int32_t baseVertexLocation, uint32_t startInstanceLocation) override;
        void setPipeline(const RenderPipeline *pipeline) override;
        void setComputePipelineLayout(const RenderPipelineLayout *pipelineLayout) override;
        void setComputePushConstants(uint32_t rangeIndex, const void *data, uint32_t offset = 0, uint32_t size = 0) override;
        void setComputeDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) override;
        void setGraphicsPipelineLayout(const RenderPipelineLayout *pipelineLayout) override;
        void setGraphicsPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset = 0, uint32_t size = 0) override;
        void setGraphicsDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) override;
        void setGraphicsDescriptorSetDynamic(RenderDescriptorSet *descriptorSet, uint32_t setIndex, const uint32_t *dynamicOffsets, uint32_t dynamicOffsetsCount) override;
        void setGraphicsDescriptorSetsDynamic(uint32_t firstSetIndex, RenderDescriptorSet *const *descriptorSets, const uint32_t *dynamicOffsets, uint32_t setCount) override;  // mandate 1231g
        void setGraphicsRootDescriptor(RenderBufferReference bufferReference, uint32_t rootDescriptorIndex) override;
        void setRaytracingPipelineLayout(const RenderPipelineLayout *pipelineLayout) override;
        void setRaytracingPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset = 0, uint32_t size = 0) override;
        void setRaytracingDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) override;
        void setIndexBuffer(const RenderIndexBufferView *view) override;
        void setVertexBuffers(uint32_t startSlot, const RenderVertexBufferView *views, uint32_t viewCount, const RenderInputSlot *inputSlots) override;
        void setViewports(const RenderViewport *viewports, uint32_t count) override;
        void setScissors(const RenderRect *scissorRects, uint32_t count) override;
        void setFramebuffer(const RenderFramebuffer *framebuffer) override;
        void setDepthBias(float depthBias, float depthBiasClamp, float slopeScaledDepthBias) override;
        void setStencilReference(uint32_t reference) override;
        void clearColor(uint32_t attachmentIndex, RenderColor colorValue, const RenderRect *clearRects, uint32_t clearRectsCount) override;
        void clearDepthStencil(bool clearDepth, bool clearStencil, float depthValue, uint32_t stencilValue, const RenderRect *clearRects, uint32_t clearRectsCount) override;
        void copyBufferRegion(RenderBufferReference dstBuffer, RenderBufferReference srcBuffer, uint64_t size) override;
        void copyTextureRegion(const RenderTextureCopyLocation &dstLocation, const RenderTextureCopyLocation &srcLocation, uint32_t dstX, uint32_t dstY, uint32_t dstZ, const RenderBox *srcBox) override;
        void copyBuffer(const RenderBuffer *dstBuffer, const RenderBuffer *srcBuffer) override;
        void copyTexture(const RenderTexture *dstTexture, const RenderTexture *srcTexture) override;
        void resolveTexture(const RenderTexture *dstTexture, const RenderTexture *srcTexture) override;
        void resolveTextureRegion(const RenderTexture *dstTexture, uint32_t dstX, uint32_t dstY, const RenderTexture *srcTexture, const RenderRect *srcRect, RenderResolveMode resolveMode) override;
        void buildBottomLevelAS(const RenderAccelerationStructure *dstAccelerationStructure, RenderBufferReference scratchBuffer, const RenderBottomLevelASBuildInfo &buildInfo) override;
        void buildTopLevelAS(const RenderAccelerationStructure *dstAccelerationStructure, RenderBufferReference scratchBuffer, RenderBufferReference instancesBuffer, const RenderTopLevelASBuildInfo &buildInfo) override;
        void discardTexture(const RenderTexture* texture) override;
        void discardStoreAttachment(const RenderTexture* texture) override;
        void preserveAttachment(const RenderTexture* texture) override;
        void resetQueryPool(const RenderQueryPool *queryPool, uint32_t queryFirstIndex, uint32_t queryCount) override;
        void writeTimestamp(const RenderQueryPool *queryPool, uint32_t queryIndex) override;
        void checkActiveRenderPass();
        void resetStateCache();
        void endActiveRenderPass();
        void setDescriptorSet(VkPipelineBindPoint bindPoint, const VulkanPipelineLayout *pipelineLayout, const RenderDescriptorSet *descriptorSet, uint32_t setIndex);
    };

    struct VulkanCommandFence : RenderCommandFence {
        VkFence vk = VK_NULL_HANDLE;
        VulkanDevice *device = nullptr;

        VulkanCommandFence(VulkanDevice *device);
        ~VulkanCommandFence() override;
    };

    struct VulkanCommandSemaphore : RenderCommandSemaphore {
        VkSemaphore vk = VK_NULL_HANDLE;
        VulkanDevice *device = nullptr;

        VulkanCommandSemaphore(VulkanDevice *device);
        ~VulkanCommandSemaphore() override;
    };

    struct VulkanCommandQueue : RenderCommandQueue {
        VulkanQueue *queue = nullptr;
        VulkanDevice *device = nullptr;
        uint32_t familyIndex = 0;
        uint32_t queueIndex = 0;
        std::unordered_set<VulkanSwapChain *> swapChains;
        RenderCommandListType type = RenderCommandListType::UNKNOWN;

        VulkanCommandQueue(VulkanDevice *device, RenderCommandListType type);
        ~VulkanCommandQueue() override;
        std::unique_ptr<RenderCommandList> createCommandList() override;
        std::unique_ptr<RenderSwapChain> createSwapChain(const RenderSwapChainDesc &desc) override;
        void executeCommandLists(const RenderCommandList **commandLists, uint32_t commandListCount, RenderCommandSemaphore **waitSemaphores, uint32_t waitSemaphoreCount, RenderCommandSemaphore **signalSemaphores, uint32_t signalSemaphoreCount, RenderCommandFence *signalFence) override;
        bool waitForCommandFence(RenderCommandFence *fence) override;
    };

    struct VulkanPool : RenderPool {
        VmaPool vk = VK_NULL_HANDLE;
        VulkanDevice *device = nullptr;

        VulkanPool(VulkanDevice *device, const RenderPoolDesc &desc);
        ~VulkanPool() override;
        std::unique_ptr<RenderBuffer> createBuffer(const RenderBufferDesc &desc) override;
        std::unique_ptr<RenderTexture> createTexture(const RenderTextureDesc &desc) override;
    };
    
    struct VulkanQueue {
        VkQueue vk;
        std::unique_ptr<std::mutex> mutex;
        std::unordered_set<const VulkanCommandQueue *> virtualQueues;
    };

    struct VulkanQueueFamily {
        std::vector<VulkanQueue> queues;

        void add(VulkanCommandQueue *virtualQueue);
        void remove(VulkanCommandQueue *virtualQueue);
    };

    struct VulkanDevice : RenderDevice {
        VkDevice vk = VK_NULL_HANDLE;
        VulkanInterface *renderInterface = nullptr;
        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties physicalDeviceProperties = {};
        VkPipelineCache pipelineCache = VK_NULL_HANDLE;
        std::string pipelineCachePath;
        uint64_t pipelineCacheKey = 0;
        size_t pipelineCacheSavedSize = 0;
        bool pipelineCacheCreateFailed = false;  // work965: see EnsureVulkanPipelineCache
        std::mutex pipelineCacheSaveMutex;
        // tw2de (2026-12-27, build 622 stability): VkPipelineCache is
        // externally synchronised. Pipeline creation takes this shared
        // (creators stay parallel, as device-proven); savePipelineCache
        // takes it unique around vkGetPipelineCacheData, so the saver
        // thread never extracts cache data while a creation is using the
        // cache -- the one pairing that was never synchronised at all.
        std::shared_mutex pipelineCacheUseMutex;
#   if defined(__SWITCH__)
        // SwitchPipelineCacheSaveOnMiss: creations that did not hit the cache (or could not tell), and that count
        // when the file was last written.
        std::atomic<uint64_t> pipelineCacheMisses{ 0 };
        uint64_t pipelineCacheSavedMisses = 0;
        bool pipelineCreationFeedback = false;
        void notePipelineCreation(VkResult result, const VkPipelineCreationFeedback &feedback, bool reported);
#   endif
        bool pipelineRobustness = false;  // tw2de: VK_EXT_pipeline_robustness (SetVulkanPipelineRobustnessOff)
        bool deviceFaultEnabled = false;  // 599: VK_EXT_device_fault feature enabled at creation
        VmaAllocator allocator = VK_NULL_HANDLE;
        uint32_t queueFamilyIndices[3] = {};
        std::vector<VulkanQueueFamily> queueFamilies;
        RenderDeviceCapabilities capabilities;
        RenderDeviceDescription description;
        VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtPipelineProperties = {};
        VkPhysicalDeviceSampleLocationsPropertiesEXT sampleLocationProperties = {};
        std::unique_ptr<RenderBuffer> nullBuffer;
        bool loadStoreOpNoneSupported = false;
        bool nullDescriptorSupported = false;
#if defined(__SWITCH__)
        bool frameGenerationCapable = false;
#endif

        VulkanDevice(VulkanInterface *renderInterface, const std::string &preferredDeviceName);
        ~VulkanDevice() override;
        std::unique_ptr<RenderDescriptorSet> createDescriptorSet(const RenderDescriptorSetDesc &desc) override;
        std::unique_ptr<RenderShader> createShader(const void *data, uint64_t size, const char *entryPointName, RenderShaderFormat format) override;
        std::unique_ptr<RenderSampler> createSampler(const RenderSamplerDesc &desc) override;
        std::unique_ptr<RenderPipeline> createComputePipeline(const RenderComputePipelineDesc &desc) override;
        std::unique_ptr<RenderPipeline> createGraphicsPipeline(const RenderGraphicsPipelineDesc &desc) override;
        std::unique_ptr<RenderPipeline> createRaytracingPipeline(const RenderRaytracingPipelineDesc &desc, const RenderPipeline *previousPipeline) override;
        std::unique_ptr<RenderCommandQueue> createCommandQueue(RenderCommandListType type) override;
        std::unique_ptr<RenderBuffer> createBuffer(const RenderBufferDesc &desc) override;
        std::unique_ptr<RenderTexture> createTexture(const RenderTextureDesc &desc) override;
        std::unique_ptr<RenderAccelerationStructure> createAccelerationStructure(const RenderAccelerationStructureDesc &desc) override;
        std::unique_ptr<RenderPool> createPool(const RenderPoolDesc &desc) override;
        std::unique_ptr<RenderPipelineLayout> createPipelineLayout(const RenderPipelineLayoutDesc &desc) override;
        std::unique_ptr<RenderCommandFence> createCommandFence() override;
        std::unique_ptr<RenderCommandSemaphore> createCommandSemaphore() override;
        std::unique_ptr<RenderFramebuffer> createFramebuffer(const RenderFramebufferDesc &desc) override;
        std::unique_ptr<RenderQueryPool> createQueryPool(uint32_t queryCount) override;
        void setBottomLevelASBuildInfo(RenderBottomLevelASBuildInfo &buildInfo, const RenderBottomLevelASMesh *meshes, uint32_t meshCount, bool preferFastBuild, bool preferFastTrace) override;
        void setTopLevelASBuildInfo(RenderTopLevelASBuildInfo &buildInfo, const RenderTopLevelASInstance *instances, uint32_t instanceCount, bool preferFastBuild, bool preferFastTrace) override;
        void setShaderBindingTableInfo(RenderShaderBindingTableInfo &tableInfo, const RenderShaderBindingGroups &groups, const RenderPipeline *pipeline, RenderDescriptorSet **descriptorSets, uint32_t descriptorSetCount) override;
        const RenderDeviceCapabilities &getCapabilities() const override;
        const RenderDeviceDescription &getDescription() const override;
        RenderSampleCounts getSampleCountsSupported(RenderFormat format) const override;
        void release();
        bool isValid() const;
        bool beginCapture() override;
        bool endCapture() override;
        bool savePipelineCache() override;
        void createPipelineCache();
    };

    struct VulkanInterface : RenderInterface {
        VkInstance instance = VK_NULL_HANDLE;
#   if defined(__SWITCH__)
        VkDebugUtilsMessengerEXT switchDebugMessenger = VK_NULL_HANDLE;
#   endif
        VkApplicationInfo appInfo = {};
        RenderInterfaceCapabilities capabilities;
        std::vector<std::string> deviceNames;

#   if PLUME_SDL_VULKAN_ENABLED
        VulkanInterface(RenderWindow sdlWindow);
#   else
        VulkanInterface();
#   endif

        ~VulkanInterface() override;
        std::unique_ptr<RenderDevice> createDevice(const std::string &preferredDeviceName) override;
        const RenderInterfaceCapabilities &getCapabilities() const override;
        const std::vector<std::string> &getDeviceNames() const override;
        bool isValid() const;
    };
    // work864: bound-set tracking for pass-merge defer, callable from
    // plume_vulkan_tw2de_ext.cpp (dynamic descriptor bind path).
    void Tw2DeferNoteBoundGraphicsSet(VulkanCommandList *list, uint32_t setIndex,
                                      const VulkanDescriptorSet *set);
};
