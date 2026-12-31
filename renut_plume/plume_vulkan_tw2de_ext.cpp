// Android port (2026-12-06): the tw2de renderer calls six plume entry points that
// the Vulkan backend vendored here never implemented. tw2de's own
// plume_render_interface.h declares them (and the Vulkan header declares the
// overrides), so a port of that renderer cannot link without them. They are
// implemented here rather than in plume_vulkan.cpp so the vendored backend stays
// diffable against its upstream.
//
// Honest scope of each:
//  - ConfigureVulkanPipelineCache / savePipelineCache: a real persistent
//    VkPipelineCache, created on first pipeline creation and written to the file
//    on save. Batch 3: the build tag IS enforced, via a sidecar file
//    (<cache>.tag): a cache file whose sidecar tag differs from the configured
//    tag (or has no sidecar) is ignored and started over, so entries from an
//    older translator/shader package do not pile up across builds. The driver
//    still validates its own header (vendor/device/UUID) on top of this.
//  - SetVulkanPreciseBarriers: the flag is stored. The backend's barriers keep
//    their existing (maximal) masks; this does not yet narrow them. It exists so
//    the renderer's toggle has somewhere to land, and it is off by default.
//  - SetVulkanPipelineRobustnessOff: wired for graphics pipelines only, and only
//    where VK_EXT_pipeline_robustness is present.
//  - setStencilReference / setGraphicsDescriptorSetDynamic / queryResults(count):
//    complete.

#include "plume_vulkan.h"

#include <cstdio>
#include <cstring>
#include <unistd.h>

#include "../src/tw2_real_fix.h"  // F37: cache-tag acceptance + save cadence decisions

extern "C" void TW2_PortLog(const char *msg);  // batch 3: cache-tag verdict in the exported log
extern "C" bool TW2_FlagFilePresent(const char *name) __attribute__((weak));  // work1026b
#include <mutex>
#include <thread>
#include <chrono>
#include <shared_mutex>
#include <string>
#include <vector>

namespace plume {

namespace {

struct Tw2deVulkanConfig {
    std::string pipelineCachePath;
    std::string pipelineCacheBuildTag;
    uint64_t pipelineCacheLegacyKey = 0;
    bool preciseBarriers = false;
    bool pipelineRobustnessOff = false;
    std::mutex mutex;
};

Tw2deVulkanConfig &Config() {
    static Tw2deVulkanConfig config;
    return config;
}

bool DeviceHasExtension(VulkanDevice *device, const char *name) {
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(device->physicalDevice, nullptr, &count, nullptr) != VK_SUCCESS || count == 0) {
        return false;
    }
    std::vector<VkExtensionProperties> props(count);
    if (vkEnumerateDeviceExtensionProperties(device->physicalDevice, nullptr, &count, props.data()) != VK_SUCCESS) {
        return false;
    }
    for (const VkExtensionProperties &prop : props) {
        if (std::strcmp(prop.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

}  // namespace

// Called by the pipeline creation sites in plume_vulkan.cpp. Returns the cache to
// hand to vkCreate*Pipelines: a real one when ConfigureVulkanPipelineCache named a
// file, otherwise VK_NULL_HANDLE (the previous behaviour).
VkPipelineCache EnsureVulkanPipelineCache(VulkanDevice *device) {
    Tw2deVulkanConfig &config = Config();
    std::lock_guard<std::mutex> lock(config.mutex);
    if (config.pipelineCachePath.empty()) {
        return VK_NULL_HANDLE;
    }
    if (device->pipelineCache != VK_NULL_HANDLE) {
        return device->pipelineCache;
    }
    // work965: a create that failed even empty is latched below; without
    // this every pipeline creation re-read the whole cache file (up to
    // the 1 GiB cap) under the config mutex and retried the same create.
    if (device->pipelineCacheCreateFailed) {
        return VK_NULL_HANDLE;
    }
    device->pipelineCachePath = config.pipelineCachePath;
    device->pipelineCacheKey = config.pipelineCacheLegacyKey;

    // Batch 3: enforce the build tag. Read the sidecar; only load the cache file when it
    // matches the configured tag. A mismatch (or a pre-tagging cache with no sidecar)
    // starts empty and the next save rewrites file + sidecar under the current tag.
    bool tagMatches = config.pipelineCacheBuildTag.empty();
    if (!tagMatches) {
        if (FILE *sidecar = fopen((config.pipelineCachePath + ".tag").c_str(), "rb")) {
            char buf[512] = {};
            const size_t got = fread(buf, 1, sizeof(buf) - 1, sidecar);
            fclose(sidecar);
            // F37: the exact tag, or a legacy translator-folded tag adopted
            // once (the driver validates its own cache header/UUID and stale
            // entries only miss; discarding the whole file per build was the
            // cold-start cost). The next save rewrites the sidecar.
            tagMatches = config.pipelineCacheBuildTag == std::string(buf, got) ||
                         tw2_real_fix::AcceptPipelineCacheSidecar(buf, got);
        }
    }
    if (!tagMatches) {
        char line[320];
        std::snprintf(line, sizeof(line),
                      "pipeline cache tag mismatch: ignoring existing cache file, starting over "
                      "(tag %.180s)",
                      config.pipelineCacheBuildTag.c_str());
        TW2_PortLog(line);
    }
    std::vector<uint8_t> initialData;
    if (tagMatches) {
      if (FILE *file = fopen(config.pipelineCachePath.c_str(), "rb")) {
        // work893: unchecked fseek/ftell fed resize() directly; a sparse
        // or corrupt multi-GB cache file would bad_alloc on the boot path
        // instead of cold-starting. Real caches are tens of MB (258 MB
        // historical worst); cap well above that.
        const bool seeked = fseek(file, 0, SEEK_END) == 0;
        const long size = seeked ? ftell(file) : -1;
        if (size > 0 && size <= (1L << 30) && fseek(file, 0, SEEK_SET) == 0) {
            initialData.resize(size_t(size));
            if (fread(initialData.data(), 1, size_t(size), file) != size_t(size)) {
                initialData.clear();
            }
        }
        fclose(file);
      }
    }

    VkPipelineCacheCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    createInfo.initialDataSize = initialData.size();
    createInfo.pInitialData = initialData.empty() ? nullptr : initialData.data();
    if (vkCreatePipelineCache(device->vk, &createInfo, nullptr, &device->pipelineCache) != VK_SUCCESS) {
        device->pipelineCache = VK_NULL_HANDLE;
        // work965: a tag-matching but corrupt cache the driver rejects
        // left pipelineCache null for the whole run: no cache was ever
        // created, saved, or replaced, and Ensure re-read the file on
        // every pipeline creation. Retry empty so this run rebuilds
        // and the next save overwrites the bad file; latch only if
        // even the empty create fails.
        if (!initialData.empty()) {
            TW2_PortLog("pipeline cache create rejected the stored data; starting with an empty cache");
            createInfo.initialDataSize = 0;
            createInfo.pInitialData = nullptr;
            if (vkCreatePipelineCache(device->vk, &createInfo, nullptr, &device->pipelineCache) != VK_SUCCESS)
                device->pipelineCache = VK_NULL_HANDLE;
        }
        if (device->pipelineCache == VK_NULL_HANDLE)
            device->pipelineCacheCreateFailed = true;
    }
    return device->pipelineCache;
}

bool VulkanPipelineRobustnessAvailable(const RenderDevice *device) {
    if (device == nullptr) {
        return false;
    }
    return DeviceHasExtension(const_cast<VulkanDevice *>(static_cast<const VulkanDevice *>(device)), VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
}

bool VulkanPipelineRobustnessOffRequested() {
    Tw2deVulkanConfig &config = Config();
    std::lock_guard<std::mutex> lock(config.mutex);
    return config.pipelineRobustnessOff;
}

void ConfigureVulkanPipelineCache(const std::string &path, const std::string &buildTag) {
    Tw2deVulkanConfig &config = Config();
    std::lock_guard<std::mutex> lock(config.mutex);
    config.pipelineCachePath = path;
    config.pipelineCacheBuildTag = buildTag;
}

void ConfigureVulkanPipelineCacheLegacyKey(uint64_t key) {
    Tw2deVulkanConfig &config = Config();
    std::lock_guard<std::mutex> lock(config.mutex);
    config.pipelineCacheLegacyKey = key;
}

void SetVulkanPreciseBarriers(bool enabled) {
    Tw2deVulkanConfig &config = Config();
    std::lock_guard<std::mutex> lock(config.mutex);
    config.preciseBarriers = enabled;
}

void SetVulkanPipelineRobustnessOff(bool enabled) {
    Tw2deVulkanConfig &config = Config();
    std::lock_guard<std::mutex> lock(config.mutex);
    config.pipelineRobustnessOff = enabled;
}

bool VulkanDevice::savePipelineCache() {
    if (pipelineCache == VK_NULL_HANDLE) {
        return false;
    }
    size_t size = 0;
    std::vector<uint8_t> data;
    {
        // tw2de (build 622 stability): VkPipelineCache is externally
        // synchronised; this saver thread used to extract the cache data
        // while render/prebuild threads created pipelines with the same
        // cache. Unique here, shared at the creation sites: extraction
        // waits for in-flight creations and blocks new ones only for the
        // copy, never for a compile. The file write below stays outside.
        std::unique_lock<std::shared_mutex> cacheLock(pipelineCacheUseMutex, std::defer_lock);
        // Bounded: a creation that never returns must not wedge this saver
        // thread for ever (the shader-store export rides the same loop).
        // Skip this save; the next cadence retries.
        for (int attempt = 0; attempt < 200 && !cacheLock.try_lock(); ++attempt)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (!cacheLock.owns_lock()) {
            TW2_PortLog("pipeline cache save skipped: creations still using the cache after 2 s");
            return false;
        }
        if (vkGetPipelineCacheData(vk, pipelineCache, &size, nullptr) != VK_SUCCESS || size == 0) {
            return false;
        }
        data.resize(size);
        if (vkGetPipelineCacheData(vk, pipelineCache, &size, data.data()) != VK_SUCCESS || size == 0) {
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(pipelineCacheSaveMutex);
    if (pipelineCachePath.empty()) {
        return false;
    }
    // F37: write to a temp file, fsync, rename over the cache, fsync the
    // directory. The old in-place truncate meant a kill mid-save (the
    // normal way this app ends) left a torn cache the next run discarded.
    const std::string tmpPath = pipelineCachePath + ".tmp";
    FILE *file = fopen(tmpPath.c_str(), "wb");
    if (file == nullptr) {
        TW2_PortLog("pipeline cache save failed: cannot open temp file");
        return false;
    }
    bool written = fwrite(data.data(), 1, size, file) == size;
    if (written) {
        written = fflush(file) == 0 && fsync(fileno(file)) == 0;
    }
    // work928: fclose was unchecked here (the tag leg below checks
    // it); a flush-on-close failure renamed a torn cache over the
    // good one and reported success.
    if (fclose(file) != 0)
        written = false;
    if (written) {
        written = rename(tmpPath.c_str(), pipelineCachePath.c_str()) == 0;
    }
    if (!written) {
        remove(tmpPath.c_str());
        TW2_PortLog("pipeline cache save failed: write/rename error, old cache kept");
        return false;
    }
    if (written) {
        // work928: pipelineCacheSavedSize was set and true returned
        // even when the tag sidecar write failed, so the saver logged
        // "saved" and its cadence (keyed on pipelines built) did not
        // retry until new pipelines compiled -- while every next run
        // discarded the cache for the stale tag. The save is only
        // whole when cache AND tag landed; SavedSize follows that.
        bool tagOk = true;
        // Batch 3: record the tag this cache was written under (sidecar, see Ensure).
        Tw2deVulkanConfig &config = Config();
        std::string tag;
        {
            std::lock_guard<std::mutex> configLock(config.mutex);
            tag = config.pipelineCacheBuildTag;
        }
        if (!tag.empty()) {
            // work893: the sidecar was truncated and rewritten in place on
            // EVERY save, usually with the identical tag, with all write
            // errors ignored. A kill in that window left a torn/empty tag
            // and the next run discarded a perfectly good cache as a tag
            // mismatch. Skip the rewrite when the sidecar already holds
            // this tag; otherwise write temp + fsync + rename like the
            // cache file itself, and name a failure instead of claiming
            // the save whole.
            const std::string tagPath = pipelineCachePath + ".tag";
            bool tagCurrent = false;
            if (FILE *existing = fopen(tagPath.c_str(), "rb")) {
                char buf[512] = {};
                const size_t got = fread(buf, 1, sizeof(buf) - 1, existing);
                fclose(existing);
                tagCurrent = tag == std::string(buf, got);
            }
            if (!tagCurrent) {
                const std::string tagTmp = tagPath + ".tmp";
                bool tagWritten = false;
                if (FILE *sidecar = fopen(tagTmp.c_str(), "wb")) {
                    tagWritten = fwrite(tag.data(), 1, tag.size(), sidecar) == tag.size() &&
                                 fflush(sidecar) == 0 && fsync(fileno(sidecar)) == 0;
                    if (fclose(sidecar) != 0)
                        tagWritten = false;
                }
                if (tagWritten)
                    tagWritten = rename(tagTmp.c_str(), tagPath.c_str()) == 0;
                if (!tagWritten) {
                    remove(tagTmp.c_str());
                    tagOk = false;
                    TW2_PortLog("pipeline cache tag sidecar write failed; next run may cold-start the cache");
                }
            }
            if (tagOk) {
                char line[160];
                std::snprintf(line, sizeof(line), "pipeline cache saved: %zu bytes (tag %.60s)",
                              size, tag.c_str());
                TW2_PortLog(line);
            }
        }
        // Directory fsync last (work928: it ran before the tag rename,
        // so the tag rename itself was never made durable): both
        // renames are covered by this one sync.
        {
            std::string dir = pipelineCachePath;
            const size_t slash = dir.find_last_of('/');
            if (slash != std::string::npos) {
                dir.resize(slash == 0 ? 1 : slash);
                if (FILE *dirFile = fopen(dir.c_str(), "rb")) {
                    fsync(fileno(dirFile));
                    fclose(dirFile);
                }
            }
        }
        if (tagOk)
            pipelineCacheSavedSize = size;
        written = tagOk;
    }
    return written;
}

void VulkanCommandList::setStencilReference(uint32_t reference) {
    // work1026b: exact repeat of the reference already recorded on
    // this list (invalidated by any recorded graphics pipeline
    // bind and by begin() via resetStateCache). Same escape as the
    // descriptor-bind cache; the check itself lives here because
    // this TU owns the entry point, the flag read is duplicated
    // once-only like Tw2DescBindCacheOff in plume_vulkan.cpp.
    static const bool off = [] {
        return TW2_FlagFilePresent != nullptr &&
               (TW2_FlagFilePresent("tw2-no-desc-bind-cache.txt") ||
                TW2_FlagFilePresent("tw2-no-plume-state-cache.txt"));
    }();
    if (!off && stencilReferenceBound &&
        boundStencilReference == reference) {
        stencilRefSkips++;
        return;
    }
    stencilRefEmits++;
    vkCmdSetStencilReference(vk, VK_STENCIL_FACE_FRONT_AND_BACK, reference);
    boundStencilReference = reference;
    stencilReferenceBound = true;
}

void VulkanCommandList::setGraphicsDescriptorSetDynamic(RenderDescriptorSet *descriptorSet, uint32_t setIndex, const uint32_t *dynamicOffsets, uint32_t dynamicOffsetsCount) {
    assert(activeGraphicsPipelineLayout != nullptr);
    assert(descriptorSet != nullptr);
    assert(setIndex < activeGraphicsPipelineLayout->descriptorSetLayouts.size());

    const VulkanDescriptorSet *interfaceSet = static_cast<const VulkanDescriptorSet *>(descriptorSet);
    Tw2DeferNoteBoundGraphicsSet(this, setIndex, interfaceSet);  // work864: pass-merge bound tracking
    // work1026b: exact-repeat bind (no write since) records nothing.
    if (tw2DescBindCached(VK_PIPELINE_BIND_POINT_GRAPHICS,
                          activeGraphicsPipelineLayout, interfaceSet,
                          setIndex, dynamicOffsets, dynamicOffsetsCount))
        return;
    vkCmdBindDescriptorSets(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, activeGraphicsPipelineLayout->vk, setIndex, 1, &interfaceSet->vk, dynamicOffsetsCount, dynamicOffsets);
    tw2DescBindNote(VK_PIPELINE_BIND_POINT_GRAPHICS,
                    activeGraphicsPipelineLayout, interfaceSet, setIndex,
                    dynamicOffsets, dynamicOffsetsCount);
}

bool VulkanQueryPool::queryResults(uint32_t count) {
    if (count == 0 || count > uint32_t(results.size())) {
        return false;
    }
    // work1001: availability + timestampValidBits masking (the raw
    // read returned undefined high bits and stale values for
    // unwritten queries). Contract unchanged: false unless every
    // query in [0, count) is available; values are masked ticks.
    // validBits==0 keeps the legacy unmasked behaviour for this
    // pool; the frame-timeline leg disables itself in that case.
    std::vector<uint64_t> raw(count * 2, 0);
    const VkResult res = vkGetQueryPoolResults(device->vk, vk, 0, count, sizeof(uint64_t) * raw.size(), raw.data(), sizeof(uint64_t) * 2,
                                               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (res != VK_SUCCESS && res != VK_NOT_READY) {
        return false;
    }
    const uint64_t mask = timestampValidBits >= 64 ? ~0ull
                          : timestampValidBits ? ((1ull << timestampValidBits) - 1ull)
                                               : ~0ull;
    for (uint32_t i = 0; i < count; i++) {
        if (raw[i * 2 + 1] == 0) {
            return false;
        }
        results[i] = raw[i * 2] & mask;
    }
    return true;
}

}  // namespace plume
