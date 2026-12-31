#pragma once

// Standalone, platform-neutral Vulkan 1.3 + VK_QCOM_image_processing v1 short-step engine.
// ZERO Windows or D3D types so Android, Linux, and Windows Vulkan callers can share it directly.
//
// Requirements:
//   - Vulkan 1.3 (synchronization2) + push descriptor (core 1.4 or VK_KHR_push_descriptor)
//   - VK_QCOM_image_processing v1 (textureBlockMatch) with R8_UNORM BLOCK_MATCHING_BIT_QCOM
//   - Ordinary DEVICE_LOCAL memory for R8 luma rings (never tile memory, never ip2)
//   - Host-cached output ring (1 packed uint32_t per 8x8 tile, ~14.4 KB at 640x360)
//   - Bit-exact parity with hexen::flow_steps::CpuShortStepMatcher (native/flow_steps.hpp)

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "vkFlowLumaUma.hpp"
#include "vkFlowLumaImg.hpp"
#include "vkFlowPyr.hpp"
#include "vkFlowBrightL0.hpp"
#include "vkFlowMatchQ.hpp"
#include "vkFlowMatchH.hpp"
#include "vkFlowMatchF.hpp"

namespace hexen::vk_flow_steps {

// Caller-supplied Vulkan function pointers (no global loader dependency; supports Vulkan 1.3 & 1.4).
struct FnTable {
    PFN_vkGetPhysicalDeviceFormatProperties2 getPhysicalDeviceFormatProperties2 = nullptr;
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements getImageMemoryRequirements = nullptr;
    PFN_vkBindImageMemory bindImageMemory = nullptr;
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImageView destroyImageView = nullptr;
    PFN_vkCreateBuffer createBuffer = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements getBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory bindBufferMemory = nullptr;
    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkMapMemory mapMemory = nullptr;
    PFN_vkUnmapMemory unmapMemory = nullptr;
    PFN_vkInvalidateMappedMemoryRanges invalidateMappedMemoryRanges = nullptr;
    PFN_vkCreateSampler createSampler = nullptr;
    PFN_vkDestroySampler destroySampler = nullptr;
    PFN_vkCreateDescriptorSetLayout createDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroyDescriptorSetLayout = nullptr;
    PFN_vkCreatePipelineLayout createPipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout destroyPipelineLayout = nullptr;
    PFN_vkCreateShaderModule createShaderModule = nullptr;
    PFN_vkDestroyShaderModule destroyShaderModule = nullptr;
    PFN_vkCreateComputePipelines createComputePipelines = nullptr;
    PFN_vkDestroyPipeline destroyPipeline = nullptr;
    PFN_vkCmdBindPipeline cmdBindPipeline = nullptr;
    PFN_vkCmdPushConstants cmdPushConstants = nullptr;
    PFN_vkCmdPushDescriptorSet cmdPushDescriptorSet = nullptr;  // core 1.4 OR vkCmdPushDescriptorSetKHR!
    PFN_vkCmdPipelineBarrier2 cmdPipelineBarrier2 = nullptr;
    PFN_vkCmdDispatch cmdDispatch = nullptr;
    PFN_vkCmdDispatchIndirect cmdDispatchIndirect = nullptr;
    PFN_vkCmdFillBuffer cmdFillBuffer = nullptr;
    PFN_vkCmdWriteTimestamp2 cmdWriteTimestamp2 = nullptr;      // optional

    bool valid() const {
        return createImage && destroyImage && getImageMemoryRequirements && bindImageMemory &&
               createImageView && destroyImageView && createBuffer && destroyBuffer &&
               getBufferMemoryRequirements && bindBufferMemory && allocateMemory && freeMemory &&
               mapMemory && unmapMemory && invalidateMappedMemoryRanges &&
               createSampler && destroySampler && createDescriptorSetLayout && destroyDescriptorSetLayout &&
               createPipelineLayout && destroyPipelineLayout && createShaderModule && destroyShaderModule &&
               createComputePipelines && destroyPipeline && cmdBindPipeline && cmdPushConstants &&
               cmdPushDescriptorSet && cmdPipelineBarrier2 && cmdDispatch && cmdDispatchIndirect &&
               cmdFillBuffer;
    }
};

// Verify that VK_FORMAT_R8_UNORM supports optimal-tiling QCOM v1 block matching + storage + sampled reads.
inline bool supports_r8_block_match(VkPhysicalDevice phys,
                                    PFN_vkGetPhysicalDeviceFormatProperties2 getFmtProps2) {
    if (!phys || !getFmtProps2) return false;
    VkFormatProperties3 fp3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 fp2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &fp3};
    getFmtProps2(phys, VK_FORMAT_R8_UNORM, &fp2);
    const VkFormatFeatureFlags2 need =
        VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT |
        VK_FORMAT_FEATURE_2_BLOCK_MATCHING_BIT_QCOM;
    return (fp3.optimalTilingFeatures & need) == need;
}

class Engine {
public:
    static constexpr uint32_t kRing = 4u;
    static constexpr uint32_t kOutRing = 8u; // >= max 3 in-flight draws + 4 bound recent step buffers
    static constexpr uint32_t kPad0 = 40u;
    static constexpr uint32_t kPad1 = 24u;
    static constexpr uint32_t kPad2 = 16u;

    struct Config {
        uint32_t width = 0;   // grid2_w (e.g. 640 or 384)
        uint32_t height = 0;  // grid2_h (e.g. 360 or 224)
        bool allow_concurrent_queues = false;
        uint32_t queue_family_a = 0;
        uint32_t queue_family_b = 0;
    };

    struct RecordInfo {
        uint32_t step_slot = 0;      // 0..kRing-1 ring slot written
        bool produced_step = false;  // false on first frame after init/reset (only built luma pyramid)
        uint32_t tile_count = 0;     // cols * rows
        VkBuffer out_tiles_buf = VK_NULL_HANDLE;
    };

    Engine() = default;
    ~Engine() { destroy(); }
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void init(VkDevice device, VkPipelineCache pipe_cache,
              const VkPhysicalDeviceMemoryProperties& mem_props,
              const FnTable& fns, const Config& cfg) {
        destroy();
        if (!device || !fns.valid() || cfg.width < 64u || cfg.height < 64u) {
            throw std::runtime_error("[vk-flow-steps] Invalid init arguments");
        }
        dev_ = device;
        fn_ = fns;
        mem_props_ = mem_props;
        cfg_ = cfg;

        w_[0] = cfg.width;
        h_[0] = cfg.height;
        w_[1] = std::max(8u, (w_[0] + 1u) / 2u);
        h_[1] = std::max(8u, (h_[0] + 1u) / 2u);
        w_[2] = std::max(8u, (w_[1] + 1u) / 2u);
        h_[2] = std::max(8u, (h_[1] + 1u) / 2u);

        c_[0] = (w_[0] + 7u) / 8u; r_[0] = (h_[0] + 7u) / 8u;
        c_[1] = (w_[1] + 7u) / 8u; r_[1] = (h_[1] + 7u) / 8u;
        c_[2] = (w_[2] + 7u) / 8u; r_[2] = (h_[2] + 7u) / 8u;

        // 1. QCOM v1 block-match sampler (unnormalized coordinates + CLAMP_TO_EDGE + NEAREST).
        VkSamplerCreateInfo bsi{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        bsi.flags = VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM;
        bsi.magFilter = VK_FILTER_NEAREST;
        bsi.minFilter = VK_FILTER_NEAREST;
        bsi.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        bsi.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        bsi.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        bsi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        bsi.unnormalizedCoordinates = VK_TRUE;
        vk_check(fn_.createSampler(dev_, &bsi, nullptr, &bm_sampler_), "vkCreateSampler(QCOM blockMatch)");

        // 2. Push-descriptor layouts & compute pipelines (pure Vulkan 1.3 + KHR_push_descriptor).
        {
            VkDescriptorSetLayoutBinding b[3]{
                {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            };
            make_pipe(b, 3, sizeof(LumaPC), vkFlowLumaUma_spv, sizeof(vkFlowLumaUma_spv),
                      pipe_cache, luma_uma_dsl_, luma_uma_pl_, luma_uma_pipe_);
        }
        {
            VkDescriptorSetLayoutBinding b[3]{
                {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            };
            make_pipe(b, 3, sizeof(LumaPC), vkFlowLumaImg_spv, sizeof(vkFlowLumaImg_spv),
                      pipe_cache, luma_img_dsl_, luma_img_pl_, luma_img_pipe_);
        }
        {
            VkDescriptorSetLayoutBinding b[3]{
                {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            };
            make_pipe(b, 3, sizeof(PyrPC), vkFlowPyr_spv, sizeof(vkFlowPyr_spv),
                      pipe_cache, pyr_dsl_, pyr_pl_, pyr_pipe_);
            make_pipe_shared_layout(pyr_pl_, vkFlowBrightL0_spv, sizeof(vkFlowBrightL0_spv),
                                    pipe_cache, bright_l0_pipe_);
        }
        {
            VkDescriptorSetLayoutBinding b[5]{
                {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            };
            make_pipe(b, 5, sizeof(MatchQPC), vkFlowMatchQ_spv, sizeof(vkFlowMatchQ_spv),
                      pipe_cache, match_q_dsl_, match_q_pl_, match_q_pipe_);
        }
        {
            VkDescriptorSetLayoutBinding b[7]{
                {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            };
            make_pipe(b, 7, sizeof(MatchHPC), vkFlowMatchH_spv, sizeof(vkFlowMatchH_spv),
                      pipe_cache, match_h_dsl_, match_h_pl_, match_h_pipe_);
            make_pipe(b, 7, sizeof(MatchFPC), vkFlowMatchF_spv, sizeof(vkFlowMatchF_spv),
                      pipe_cache, match_f_dsl_, match_f_pl_, match_f_pipe_);
        }

        // 3. Allocate persistent ordinary device-local R8_UNORM luma rings + adjPrev scratch.
        const VkImageUsageFlags r8Usage =
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_SAMPLE_BLOCK_MATCH_BIT_QCOM | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        for (uint32_t s = 0; s < kRing; ++s) {
            ring_[s].l[0] = make_r8_image(w_[0] + 2u * kPad0, h_[0] + 2u * kPad0, r8Usage);
            ring_[s].l[1] = make_r8_image(w_[1] + 2u * kPad1, h_[1] + 2u * kPad1, r8Usage);
            ring_[s].l[2] = make_r8_image(w_[2] + 2u * kPad2, h_[2] + 2u * kPad2, r8Usage);
        }
        adj_prev_.l[0] = make_r8_image(w_[0] + 2u * kPad0, h_[0] + 2u * kPad0, r8Usage);
        adj_prev_.l[1] = make_r8_image(w_[1] + 2u * kPad1, h_[1] + 2u * kPad1, r8Usage);
        adj_prev_.l[2] = make_r8_image(w_[2] + 2u * kPad2, h_[2] + 2u * kPad2, r8Usage);

        // 4. Allocate StepMeta (device-local + indirect + transfer dst), intermediate Q/H buffers,
        //    and host-cached output tile ring (~14.4 KB per slot at 640x360).
        meta_buf_ = make_buffer(sizeof(StepMeta),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            false, false);
        q_buf_ = make_buffer(VkDeviceSize(c_[2]) * VkDeviceSize(r_[2]) * 4u,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, false);
        h_buf_ = make_buffer(VkDeviceSize(c_[1]) * VkDeviceSize(r_[1]) * 4u,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, false);

        const VkDeviceSize tileBytes = VkDeviceSize(c_[0]) * VkDeviceSize(r_[0]) * 4u;
        for (uint32_t s = 0; s < kOutRing; ++s) {
            out_tiles_[s] = make_buffer(tileBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, true);
            if (out_tiles_[s].mapped) std::memset(out_tiles_[s].mapped, 0, size_t(tileBytes));
        }

        reset_history();
        ready_ = true;
    }

    void destroy() {
        if (!dev_) return;
        for (auto& p : ring_) {
            for (int i = 0; i < 3; ++i) destroy_image(p.l[i]);
        }
        for (int i = 0; i < 3; ++i) destroy_image(adj_prev_.l[i]);
        destroy_buffer(meta_buf_);
        destroy_buffer(q_buf_);
        destroy_buffer(h_buf_);
        for (auto& b : out_tiles_) destroy_buffer(b);

        auto dp = [&](VkPipeline& p) { if (p) { fn_.destroyPipeline(dev_, p, nullptr); p = VK_NULL_HANDLE; } };
        auto dpl = [&](VkPipelineLayout& p) { if (p) { fn_.destroyPipelineLayout(dev_, p, nullptr); p = VK_NULL_HANDLE; } };
        auto ddsl = [&](VkDescriptorSetLayout& p) { if (p) { fn_.destroyDescriptorSetLayout(dev_, p, nullptr); p = VK_NULL_HANDLE; } };
        dp(luma_uma_pipe_); dp(luma_img_pipe_); dp(pyr_pipe_); dp(bright_l0_pipe_);
        dp(match_q_pipe_); dp(match_h_pipe_); dp(match_f_pipe_);
        dpl(luma_uma_pl_); dpl(luma_img_pl_); dpl(pyr_pl_); dpl(match_q_pl_); dpl(match_h_pl_); dpl(match_f_pl_);
        ddsl(luma_uma_dsl_); ddsl(luma_img_dsl_); ddsl(pyr_dsl_); ddsl(match_q_dsl_); ddsl(match_h_dsl_); ddsl(match_f_dsl_);
        if (bm_sampler_) { fn_.destroySampler(dev_, bm_sampler_, nullptr); bm_sampler_ = VK_NULL_HANDLE; }
        dev_ = VK_NULL_HANDLE;
        ready_ = false;
    }

    bool ready() const { return ready_; }
    uint32_t width() const { return w_[0]; }
    uint32_t height() const { return h_[0]; }
    uint32_t cols() const { return c_[0]; }
    uint32_t rows() const { return r_[0]; }
    uint32_t tile_count() const { return c_[0] * r_[0]; }

    void reset_history() {
        has_prev_ = false;
        has_last_step_ = false;
        cur_slot_ = 0;
        out_cur_slot_ = 0;
        prev_slot_ = 0;
        last_step_slot_ = 0;
    }

    // Record short-step work reading from a RGBA16F UMA proxy SSBO (used by Vulkan Apex).
    RecordInfo record_from_uma_buffer(VkCommandBuffer cmd, VkBuffer uma_buf,
                                      uint32_t src_stride_px, uint32_t y_offset,
                                      VkQueryPool query_pool = VK_NULL_HANDLE,
                                      uint32_t query_start = 0u) {
        return record_common(cmd, false, uma_buf, VK_NULL_HANDLE, src_stride_px, y_offset, query_pool, query_start);
    }

    // Record short-step work reading from a caller-owned RGBA16F VkImageView (portable Android/Linux/test API).
    RecordInfo record_from_image(VkCommandBuffer cmd, VkImageView src_rgba16f_view,
                                 uint32_t y_offset = 0u,
                                 VkQueryPool query_pool = VK_NULL_HANDLE,
                                 uint32_t query_start = 0u) {
        return record_common(cmd, true, VK_NULL_HANDLE, src_rgba16f_view, w_[0], y_offset, query_pool, query_start);
    }

    // Read packed 32-bit tiles from host-cached memory AFTER the caller's timeline semaphore completes.
    const uint32_t* read_tiles(uint32_t step_slot) const {
        const auto& b = out_tiles_[step_slot % kOutRing];
        if (!b.mapped) return nullptr;
        if (b.host_cached && !b.host_coherent) {
            VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, b.mem, 0, VK_WHOLE_SIZE};
            fn_.invalidateMappedMemoryRanges(dev_, 1, &mr);
        }
        return static_cast<const uint32_t*>(b.mapped);
    }

    VkBuffer tile_buffer(uint32_t step_slot) const {
        return out_tiles_[step_slot % kOutRing].buf;
    }

    VkImage l0_image(uint32_t step_slot) const {
        return ring_[step_slot % kRing].l[0].image;
    }

private:
    struct LumaPC {
        int32_t width, height, pad, yOffset, srcStride;
        uint32_t curSlot;
    };
    struct PyrPC {
        int32_t srcW, srcH, srcPad, dstW, dstH, dstPad;
        uint32_t curSlot, prevSlot, flags;
    };
    struct MatchQPC {
        uint32_t c2, r2, pad2;
    };
    struct MatchHPC {
        uint32_t c1, r1, c2, r2, c0, r0, pad1, hasLastStep;
    };
    struct MatchFPC {
        uint32_t c0, r0, c1, r1, pad0, hasLastStep;
    };
    struct StepMeta {
        uint32_t lumaSum[4];
        uint32_t meanLuma[4];
        uint32_t adjActive;
        uint32_t adjRatioMode;
        uint32_t adjScaleQ8;
        int32_t  adjDelta;
        uint32_t dispL0[4];
        uint32_t dispL1[4];
        uint32_t dispL2[4];
    };

    struct ImgObj {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };
    struct PyrSlot {
        ImgObj l[3];
    };
    struct BufObj {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* mapped = nullptr;
        VkDeviceSize size = 0;
        bool host_cached = false;
        bool host_coherent = false;
    };

    static void vk_check(VkResult r, const char* what) {
        if (r != VK_SUCCESS) {
            throw std::runtime_error(std::string("[vk-flow-steps] ") + what + " failed (VkResult " + std::to_string(int(r)) + ")");
        }
    }

    uint32_t find_mem_type(uint32_t bits, VkMemoryPropertyFlags want, bool forbid_tile_heap) const {
        for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) == 0u) continue;
            const auto& mt = mem_props_.memoryTypes[i];
            if ((mt.propertyFlags & want) != want) continue;
            if (forbid_tile_heap &&
                (mem_props_.memoryHeaps[mt.heapIndex].flags & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) != 0u) {
                continue;
            }
            return i;
        }
        return UINT32_MAX;
    }

    ImgObj make_r8_image(uint32_t w, uint32_t h, VkImageUsageFlags usage) {
        ImgObj im{};
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R8_UNORM;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        uint32_t fams[2] = {cfg_.queue_family_a, cfg_.queue_family_b};
        if (cfg_.allow_concurrent_queues && cfg_.queue_family_a != cfg_.queue_family_b) {
            ci.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ci.queueFamilyIndexCount = 2;
            ci.pQueueFamilyIndices = fams;
        } else {
            ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        }
        vk_check(fn_.createImage(dev_, &ci, nullptr, &im.image), "vkCreateImage(R8)");
        VkMemoryRequirements mr{};
        fn_.getImageMemoryRequirements(dev_, im.image, &mr);
        const uint32_t mt = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
        if (mt == UINT32_MAX) throw std::runtime_error("[vk-flow-steps] No ordinary DEVICE_LOCAL memory for R8 image");
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
        vk_check(fn_.allocateMemory(dev_, &mai, nullptr, &im.mem), "vkAllocateMemory(R8)");
        vk_check(fn_.bindImageMemory(dev_, im.image, im.mem, 0), "vkBindImageMemory(R8)");

        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R8_UNORM;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(fn_.createImageView(dev_, &vi, nullptr, &im.view), "vkCreateImageView(R8)");
        return im;
    }

    void destroy_image(ImgObj& im) {
        if (im.view) { fn_.destroyImageView(dev_, im.view, nullptr); im.view = VK_NULL_HANDLE; }
        if (im.image) { fn_.destroyImage(dev_, im.image, nullptr); im.image = VK_NULL_HANDLE; }
        if (im.mem) { fn_.freeMemory(dev_, im.mem, nullptr); im.mem = VK_NULL_HANDLE; }
        im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }

    BufObj make_buffer(VkDeviceSize bytes, VkBufferUsageFlags usage, bool host_visible, bool prefer_cached) {
        BufObj b{};
        b.size = bytes;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = usage;
        uint32_t fams[2] = {cfg_.queue_family_a, cfg_.queue_family_b};
        if (cfg_.allow_concurrent_queues && cfg_.queue_family_a != cfg_.queue_family_b) {
            bci.sharingMode = VK_SHARING_MODE_CONCURRENT;
            bci.queueFamilyIndexCount = 2;
            bci.pQueueFamilyIndices = fams;
        } else {
            bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        }
        vk_check(fn_.createBuffer(dev_, &bci, nullptr, &b.buf), "vkCreateBuffer");
        VkMemoryRequirements mr{};
        fn_.getBufferMemoryRequirements(dev_, b.buf, &mr);

        uint32_t mt = UINT32_MAX;
        if (host_visible) {
            if (prefer_cached) {
                mt = find_mem_type(mr.memoryTypeBits,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true);
                if (mt == UINT32_MAX)
                    mt = find_mem_type(mr.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true);
                if (mt == UINT32_MAX)
                    mt = find_mem_type(mr.memoryTypeBits,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true);
                if (mt == UINT32_MAX)
                    mt = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, true);
            }
            if (mt == UINT32_MAX)
                mt = find_mem_type(mr.memoryTypeBits,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
            if (mt == UINT32_MAX)
                mt = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
        } else {
            mt = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
        }
        if (mt == UINT32_MAX) throw std::runtime_error("[vk-flow-steps] No matching memory type for buffer");

        const auto pf = mem_props_.memoryTypes[mt].propertyFlags;
        b.host_cached = (pf & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        b.host_coherent = (pf & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
        vk_check(fn_.allocateMemory(dev_, &mai, nullptr, &b.mem), "vkAllocateMemory(buf)");
        vk_check(fn_.bindBufferMemory(dev_, b.buf, b.mem, 0), "vkBindBufferMemory(buf)");
        if (host_visible) {
            vk_check(fn_.mapMemory(dev_, b.mem, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory");
        }
        return b;
    }

    void destroy_buffer(BufObj& b) {
        if (b.mapped && b.mem) { fn_.unmapMemory(dev_, b.mem); b.mapped = nullptr; }
        if (b.buf) { fn_.destroyBuffer(dev_, b.buf, nullptr); b.buf = VK_NULL_HANDLE; }
        if (b.mem) { fn_.freeMemory(dev_, b.mem, nullptr); b.mem = VK_NULL_HANDLE; }
    }

    void make_pipe(const VkDescriptorSetLayoutBinding* bindings, uint32_t count, uint32_t pc_bytes,
                   const uint32_t* spv, size_t spv_bytes, VkPipelineCache cache,
                   VkDescriptorSetLayout& dsl, VkPipelineLayout& pl, VkPipeline& pipe) {
        VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        dci.bindingCount = count;
        dci.pBindings = bindings;
        vk_check(fn_.createDescriptorSetLayout(dev_, &dci, nullptr, &dsl), "vkCreateDescriptorSetLayout");

        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, pc_bytes};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &dsl;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
        vk_check(fn_.createPipelineLayout(dev_, &plci, nullptr, &pl), "vkCreatePipelineLayout");

        make_pipe_shared_layout(pl, spv, spv_bytes, cache, pipe);
    }

    void make_pipe_shared_layout(VkPipelineLayout pl, const uint32_t* spv, size_t spv_bytes,
                                 VkPipelineCache cache, VkPipeline& pipe) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = spv_bytes;
        smci.pCode = spv;
        VkShaderModule mod = VK_NULL_HANDLE;
        vk_check(fn_.createShaderModule(dev_, &smci, nullptr, &mod), "vkCreateShaderModule");

        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                    VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
        cp.layout = pl;
        vk_check(fn_.createComputePipelines(dev_, cache, 1, &cp, nullptr, &pipe), "vkCreateComputePipelines");
        fn_.destroyShaderModule(dev_, mod, nullptr);
    }

    static VkImageMemoryBarrier2 make_img_bar(ImgObj& im, VkImageLayout new_layout,
                                              VkPipelineStageFlags2 src_s, VkAccessFlags2 src_a,
                                              VkPipelineStageFlags2 dst_s, VkAccessFlags2 dst_a,
                                              bool discard_old = false) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = src_s;
        b.srcAccessMask = src_a;
        b.dstStageMask = dst_s;
        b.dstAccessMask = dst_a;
        b.oldLayout = discard_old ? VK_IMAGE_LAYOUT_UNDEFINED : im.layout;
        b.newLayout = new_layout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        im.layout = new_layout;
        return b;
    }

    void mem_bar(VkCommandBuffer cmd, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                 VkPipelineStageFlags2 ds, VkAccessFlags2 da) const {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, ss, sa, ds, da};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &mb;
        fn_.cmdPipelineBarrier2(cmd, &dep);
    }

    RecordInfo record_common(VkCommandBuffer cmd, bool src_is_image,
                             VkBuffer uma_buf, VkImageView src_img_view,
                             uint32_t src_stride_px, uint32_t y_offset,
                             VkQueryPool query_pool, uint32_t query_start) {
        const uint32_t slot = cur_slot_;
        const uint32_t out_slot = out_cur_slot_;
        PyrSlot& cur = ring_[slot];
        const bool do_match = has_prev_;
        const uint32_t pslot = prev_slot_;

        if (query_pool && fn_.cmdWriteTimestamp2) {
            fn_.cmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, query_pool, query_start + 0u);
        }

        // 0. Zero meta.lumaSum[slot]
        fn_.cmdFillBuffer(cmd, meta_buf_.buf, VkDeviceSize(slot) * 4u, 4u, 0u);
        {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
            VkImageMemoryBarrier2 ib = make_img_bar(cur.l[0], VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, true);
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &mb;
            dep.imageMemoryBarrierCount = 1; dep.pImageMemoryBarriers = &ib;
            fn_.cmdPipelineBarrier2(cmd, &dep);
        }

        // 1. Pass 1: RGB -> padded 8-bit L0 + lumaSum atomic
        {
            LumaPC pc{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0), int32_t(y_offset), int32_t(src_stride_px), slot};
            VkDescriptorImageInfo dstL0{VK_NULL_HANDLE, cur.l[0].view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo metaInfo{meta_buf_.buf, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet w[3]{};
            VkDescriptorBufferInfo srcBufInfo{uma_buf, 0, VK_WHOLE_SIZE};
            VkDescriptorImageInfo srcImgInfo{VK_NULL_HANDLE, src_img_view, VK_IMAGE_LAYOUT_GENERAL};
            if (src_is_image) {
                w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1,
                        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &srcImgInfo, nullptr, nullptr};
            } else {
                w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1,
                        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &srcBufInfo, nullptr};
            }
            w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dstL0, nullptr, nullptr};
            w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1,
                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &metaInfo, nullptr};
            const VkPipeline pipe = src_is_image ? luma_img_pipe_ : luma_uma_pipe_;
            const VkPipelineLayout pl = src_is_image ? luma_img_pl_ : luma_uma_pl_;
            fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 3, w);
            fn_.cmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            fn_.cmdDispatch(cmd, (w_[0] + 2u * kPad0 + 7u) / 8u, (h_[0] + 2u * kPad0 + 7u) / 8u, 1u);
        }

        // 2. Pass 2a: L0 -> L1 + meanLuma + BrightnessAdjust indirect setup
        {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
            VkImageMemoryBarrier2 ib = make_img_bar(cur.l[1], VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, true);
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &mb;
            dep.imageMemoryBarrierCount = 1; dep.pImageMemoryBarriers = &ib;
            fn_.cmdPipelineBarrier2(cmd, &dep);

            PyrPC pc{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0),
                     int32_t(w_[1]), int32_t(h_[1]), int32_t(kPad1),
                     slot, pslot, 1u | (do_match ? 2u : 0u)};
            VkDescriptorImageInfo s0{VK_NULL_HANDLE, cur.l[0].view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo d1{VK_NULL_HANDLE, cur.l[1].view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo mi{meta_buf_.buf, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet w[3]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &s0, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &d1, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &mi, nullptr},
            };
            fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pyr_pipe_);
            fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pyr_pl_, 0, 3, w);
            fn_.cmdPushConstants(cmd, pyr_pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            fn_.cmdDispatch(cmd, (w_[1] + 2u * kPad1 + 7u) / 8u, (h_[1] + 2u * kPad1 + 7u) / 8u, 1u);
        }

        // 3. Pass 2b: L1 -> L2
        {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
            VkImageMemoryBarrier2 ib = make_img_bar(cur.l[2], VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, true);
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &mb;
            dep.imageMemoryBarrierCount = 1; dep.pImageMemoryBarriers = &ib;
            fn_.cmdPipelineBarrier2(cmd, &dep);

            PyrPC pc{int32_t(w_[1]), int32_t(h_[1]), int32_t(kPad1),
                     int32_t(w_[2]), int32_t(h_[2]), int32_t(kPad2),
                     slot, pslot, 0u};
            VkDescriptorImageInfo s1{VK_NULL_HANDLE, cur.l[1].view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo d2{VK_NULL_HANDLE, cur.l[2].view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo mi{meta_buf_.buf, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet w[3]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &s1, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &d2, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &mi, nullptr},
            };
            fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pyr_pl_, 0, 3, w);
            fn_.cmdPushConstants(cmd, pyr_pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            fn_.cmdDispatch(cmd, (w_[2] + 2u * kPad2 + 7u) / 8u, (h_[2] + 2u * kPad2 + 7u) / 8u, 1u);
        }

        if (do_match) {
            PyrSlot& prev = ring_[pslot];

            // 4. Indirect Brightness-Adjusted Prev Pyramid (0 workgroups / 0.000 ms on normal frames!)
            {
                VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
                VkImageMemoryBarrier2 ibs[2]{
                    make_img_bar(prev.l[0], VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, false),
                    make_img_bar(adj_prev_.l[0], VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, true),
                };
                VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &mb;
                dep.imageMemoryBarrierCount = 2; dep.pImageMemoryBarriers = ibs;
                fn_.cmdPipelineBarrier2(cmd, &dep);

                PyrPC pc0{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0),
                          int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0), slot, pslot, 0u};
                VkDescriptorImageInfo sp{VK_NULL_HANDLE, prev.l[0].view, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo da{VK_NULL_HANDLE, adj_prev_.l[0].view, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorBufferInfo mi{meta_buf_.buf, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet w[3]{
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sp, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &da, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &mi, nullptr},
                };
                fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bright_l0_pipe_);
                fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pyr_pl_, 0, 3, w);
                fn_.cmdPushConstants(cmd, pyr_pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc0), &pc0);
                fn_.cmdDispatchIndirect(cmd, meta_buf_.buf, offsetof(StepMeta, dispL0));

                // adjPrev L0 -> L1
                VkImageMemoryBarrier2 ib1 = make_img_bar(adj_prev_.l[1], VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, true);
                VkMemoryBarrier2 mb1{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
                VkDependencyInfo dep1{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                dep1.memoryBarrierCount = 1; dep1.pMemoryBarriers = &mb1;
                dep1.imageMemoryBarrierCount = 1; dep1.pImageMemoryBarriers = &ib1;
                fn_.cmdPipelineBarrier2(cmd, &dep1);

                PyrPC pc1{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0),
                          int32_t(w_[1]), int32_t(h_[1]), int32_t(kPad1), slot, pslot, 0u};
                VkDescriptorImageInfo sa0{VK_NULL_HANDLE, adj_prev_.l[0].view, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo da1{VK_NULL_HANDLE, adj_prev_.l[1].view, VK_IMAGE_LAYOUT_GENERAL};
                w[0].pImageInfo = &sa0;
                w[1].pImageInfo = &da1;
                fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pyr_pipe_);
                fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pyr_pl_, 0, 3, w);
                fn_.cmdPushConstants(cmd, pyr_pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc1), &pc1);
                fn_.cmdDispatchIndirect(cmd, meta_buf_.buf, offsetof(StepMeta, dispL1));

                // adjPrev L1 -> L2
                VkImageMemoryBarrier2 ib2 = make_img_bar(adj_prev_.l[2], VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, true);
                dep1.pImageMemoryBarriers = &ib2;
                fn_.cmdPipelineBarrier2(cmd, &dep1);

                PyrPC pc2{int32_t(w_[1]), int32_t(h_[1]), int32_t(kPad1),
                          int32_t(w_[2]), int32_t(h_[2]), int32_t(kPad2), slot, pslot, 0u};
                VkDescriptorImageInfo sa1{VK_NULL_HANDLE, adj_prev_.l[1].view, VK_IMAGE_LAYOUT_GENERAL};
                VkDescriptorImageInfo da2{VK_NULL_HANDLE, adj_prev_.l[2].view, VK_IMAGE_LAYOUT_GENERAL};
                w[0].pImageInfo = &sa1;
                w[1].pImageInfo = &da2;
                fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pyr_pl_, 0, 3, w);
                fn_.cmdPushConstants(cmd, pyr_pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc2), &pc2);
                fn_.cmdDispatchIndirect(cmd, meta_buf_.buf, offsetof(StepMeta, dispL2));
            }

            // Transition cur, prev, adjPrev pyramids -> SHADER_READ_ONLY_OPTIMAL for QCOM block-match sampling.
            {
                VkImageMemoryBarrier2 bars[9]{};
                int nb = 0;
                for (int lev = 0; lev < 3; ++lev) {
                    bars[nb++] = make_img_bar(cur.l[lev], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, false);
                    bars[nb++] = make_img_bar(prev.l[lev], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, false);
                    bars[nb++] = make_img_bar(adj_prev_.l[lev], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, false);
                }
                VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                dep.imageMemoryBarrierCount = uint32_t(nb);
                dep.pImageMemoryBarriers = bars;
                fn_.cmdPipelineBarrier2(cmd, &dep);
            }

            // 5. Pass 3: Quarter-size L2 block match
            {
                MatchQPC pc{c_[2], r_[2], kPad2};
                VkDescriptorImageInfo c2i{bm_sampler_, cur.l[2].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorImageInfo p2i{bm_sampler_, prev.l[2].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorImageInfo a2i{bm_sampler_, adj_prev_.l[2].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorBufferInfo mi{meta_buf_.buf, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo qi{q_buf_.buf, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet w[5]{
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &c2i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &p2i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &a2i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &mi, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &qi, nullptr},
                };
                fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, match_q_pipe_);
                fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, match_q_pl_, 0, 5, w);
                fn_.cmdPushConstants(cmd, match_q_pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                fn_.cmdDispatch(cmd, (c_[2] + 7u) / 8u, (r_[2] + 7u) / 8u, 1u);
            }

            // 6. Pass 4: Half-size L1 block match
            {
                mem_bar(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

                MatchHPC pc{c_[1], r_[1], c_[2], r_[2], c_[0], r_[0], kPad1, has_last_step_ ? 1u : 0u};
                VkDescriptorImageInfo c1i{bm_sampler_, cur.l[1].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorImageInfo p1i{bm_sampler_, prev.l[1].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorImageInfo a1i{bm_sampler_, adj_prev_.l[1].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorBufferInfo mi{meta_buf_.buf, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo qi{q_buf_.buf, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo li{out_tiles_[last_step_slot_].buf, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo hi{h_buf_.buf, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet w[7]{
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &c1i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &p1i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &a1i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &mi, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &qi, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &li, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &hi, nullptr},
                };
                fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, match_h_pipe_);
                fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, match_h_pl_, 0, 7, w);
                fn_.cmdPushConstants(cmd, match_h_pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                fn_.cmdDispatch(cmd, (c_[1] + 7u) / 8u, (r_[1] + 7u) / 8u, 1u);
            }

            // 7. Pass 5: Full-size L0 block match -> packed uint32_t host-cached tiles
            {
                mem_bar(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

                MatchFPC pc{c_[0], r_[0], c_[1], r_[1], kPad0, has_last_step_ ? 1u : 0u};
                VkDescriptorImageInfo c0i{bm_sampler_, cur.l[0].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorImageInfo p0i{bm_sampler_, prev.l[0].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorImageInfo a0i{bm_sampler_, adj_prev_.l[0].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorBufferInfo mi{meta_buf_.buf, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo hi{h_buf_.buf, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo li{out_tiles_[last_step_slot_].buf, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo oi{out_tiles_[out_slot].buf, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet w[7]{
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &c0i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &p0i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &a0i, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &mi, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &hi, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &li, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &oi, nullptr},
                };
                fn_.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, match_f_pipe_);
                fn_.cmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, match_f_pl_, 0, 7, w);
                fn_.cmdPushConstants(cmd, match_f_pl_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                fn_.cmdDispatch(cmd, (c_[0] + 7u) / 8u, (r_[0] + 7u) / 8u, 1u);

                // Make packed tiles visible to host & subsequent GPU catch-up reads
                mem_bar(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            }

            has_last_step_ = true;
            last_step_slot_ = out_slot;
            out_cur_slot_ = (out_slot + 1u) % kOutRing;
        }

        if (query_pool && fn_.cmdWriteTimestamp2) {
            fn_.cmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, query_pool, query_start + 1u);
        }

        prev_slot_ = slot;
        has_prev_ = true;
        cur_slot_ = (cur_slot_ + 1u) % kRing;

        RecordInfo info{};
        info.step_slot = out_slot;
        info.produced_step = do_match;
        info.tile_count = c_[0] * r_[0];
        info.out_tiles_buf = out_tiles_[out_slot].buf;
        return info;
    }

    VkDevice dev_ = VK_NULL_HANDLE;
    FnTable fn_{};
    VkPhysicalDeviceMemoryProperties mem_props_{};
    Config cfg_{};
    bool ready_ = false;

    uint32_t w_[3]{}, h_[3]{};
    uint32_t c_[3]{}, r_[3]{};

    VkSampler bm_sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout luma_uma_dsl_ = VK_NULL_HANDLE, luma_img_dsl_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout pyr_dsl_ = VK_NULL_HANDLE, match_q_dsl_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout match_h_dsl_ = VK_NULL_HANDLE, match_f_dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout luma_uma_pl_ = VK_NULL_HANDLE, luma_img_pl_ = VK_NULL_HANDLE;
    VkPipelineLayout pyr_pl_ = VK_NULL_HANDLE, match_q_pl_ = VK_NULL_HANDLE;
    VkPipelineLayout match_h_pl_ = VK_NULL_HANDLE, match_f_pl_ = VK_NULL_HANDLE;
    VkPipeline luma_uma_pipe_ = VK_NULL_HANDLE, luma_img_pipe_ = VK_NULL_HANDLE;
    VkPipeline pyr_pipe_ = VK_NULL_HANDLE, bright_l0_pipe_ = VK_NULL_HANDLE;
    VkPipeline match_q_pipe_ = VK_NULL_HANDLE, match_h_pipe_ = VK_NULL_HANDLE, match_f_pipe_ = VK_NULL_HANDLE;

    PyrSlot ring_[kRing]{};
    PyrSlot adj_prev_{};
    BufObj meta_buf_{}, q_buf_{}, h_buf_{};
    BufObj out_tiles_[kOutRing]{};

    bool has_prev_ = false;
    bool has_last_step_ = false;
    uint32_t cur_slot_ = 0;
    uint32_t out_cur_slot_ = 0;
    uint32_t prev_slot_ = 0;
    uint32_t last_step_slot_ = 0;
};

}  // namespace hexen::vk_flow_steps
