// HexEn Vulkan 1.4 Apex Backend — Console-Grade Adreno X2-90 Pure Vulkan Renderer.
//
// Architectural pillars learned from DX12 Overlap (r15-r28) + Adreno X2-90 Vulkan 1.4 silicon:
//   1. Vulkan 1.4 Core zero-overhead submission: VK_KHR_dynamic_rendering, VK_KHR_synchronization2,
//      VK_KHR_push_descriptor (zero VkDescriptorPool/set churn), VK_KHR_unified_image_layouts
//      (all images stay VK_IMAGE_LAYOUT_GENERAL), VK_KHR_internally_synchronized_queues.
//   2. Single-pass hardware area-averaged proxy via VK_QCOM_image_processing (textureBoxFilterQCOM)
//      eliminating DX12's 2-pass csAreaMid intermediate texture for both HDR FP16 and SDR BGRA8.
//   3. On-chip 15.625 MiB Adreno GMEM (VK_QCOM_tile_memory_heap, vkCmdBindTileMemoryQCOM) for
//      transient intermediate GPU textures, strictly honoring queueSubmitBoundary=0.
//   4. Host-cached UMA direct proxy write (DEVICE_LOCAL|HOST_VISIBLE|HOST_CACHED) + Vulkan 1.4
//      host image copy (vkCopyMemoryToImage) for tiled guide/edit grids -> zero staging copies.
//   5. Wave-64 native FP16 shaders (8x8 = 64 lanes) with 100% r28 Apex Lock color-guided
//      disocclusion parity, Surface Lock, HUD Guard, Split view, 1x_640 & 2x_320_384 grids.
//   6. Zero-backlog VSync via VK_KHR_present_mode_fifo_latest_ready (HDR FP16 & SDR BGRA8) +
//      VK_EXT_external_memory_acquire_unmodified + WDDM signaled-fence semaphore skip (-92% stall).

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR

#include "vulkan_apex.hpp"
#include "vk_clock.hpp"
#include "vk_contention_policy.hpp"
#include "vk_recovery.hpp"
#include "vk_flow_steps.hpp"
#include "vk_input_producer.hpp"
#ifdef _WIN32
#include "vk_dx12_input_producer.hpp"
#include <dcomp.h>
#endif
#include <dxgi1_4.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "vkApexProxyBox.hpp"
#include "vkApexProxyBoxNoSubgroup.hpp"
#include "vkApexProxyFallback.hpp"
#include "vkApexIonLift.hpp"
#include "vkApexFlow.hpp"
#include "vkApexFlowWide.hpp"
#include "vkApexFlowCatchup.hpp"
#include "vkApexFlowCatchup8x8.hpp"
#include "vkApexFsVert.hpp"
#include "vkApexReconstruct.hpp"
#include "vkApexWarp.hpp"

namespace hexen::vk_apex {
namespace {

using Microsoft::WRL::ComPtr;

void vk_check(VkResult r, const char* step) {
    if (r != VK_SUCCESS)
        throw std::runtime_error(std::string("[vk-apex] ") + step + " failed (VkResult " + std::to_string(int(r)) + ")");
}

void hr_check(HRESULT hr, const char* step) {
    if (FAILED(hr))
        throw std::runtime_error(std::string("[vk-apex] ") + step + " failed (HRESULT " + std::to_string(long(hr)) + ")");
}

struct NtHandle {
    HANDLE value = nullptr;
    ~NtHandle() { if (value) CloseHandle(value); }
    NtHandle() = default;
    NtHandle(const NtHandle&) = delete;
    NtHandle& operator=(const NtHandle&) = delete;
};

#define APEX_INST_FNS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceFeatures2) X(EnumerateDeviceExtensionProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceQueueFamilyProperties2) \
    X(GetPhysicalDeviceMemoryProperties2) \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) X(GetPhysicalDeviceSurfaceSupportKHR) \
    X(GetPhysicalDeviceSurfaceFormatsKHR) X(GetPhysicalDeviceSurfacePresentModesKHR) \
    X(CreateWin32SurfaceKHR) X(DestroySurfaceKHR) X(CreateDevice) X(GetDeviceProcAddr) \
    X(GetPhysicalDeviceImageFormatProperties2) X(GetPhysicalDeviceFormatProperties2)

#define APEX_DEV_FNS(X) \
    X(DestroyDevice) X(GetDeviceQueue2) X(DeviceWaitIdle) \
    X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) \
    X(AcquireNextImageKHR) X(QueuePresentKHR) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(GetImageMemoryRequirements2) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) \
    X(FlushMappedMemoryRanges) X(InvalidateMappedMemoryRanges) \
    X(CreateSampler) X(DestroySampler) \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) \
    X(CreatePipelineCache) X(DestroyPipelineCache) \
    X(CreateComputePipelines) X(CreateGraphicsPipelines) X(DestroyPipeline) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) \
    X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdBindPipeline) X(CmdPushConstants) \
    X(CmdPipelineBarrier2) X(CmdDispatch) X(CmdDispatchIndirect) X(CmdFillBuffer) \
    X(CmdBeginRendering) X(CmdEndRendering) \
    X(CmdSetViewport) X(CmdSetScissor) X(CmdDraw) \
    X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) \
    X(CreateSemaphore) X(DestroySemaphore) X(WaitSemaphores) X(GetSemaphoreCounterValue) \
    X(CreateFence) X(DestroyFence) X(GetFenceStatus) X(ResetFences) X(WaitForFences) \
    X(QueueSubmit2) \
    X(ImportSemaphoreWin32HandleKHR) X(GetMemoryWin32HandlePropertiesKHR) \
    X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) \
    X(CmdResetQueryPool) X(CmdWriteTimestamp2)

struct ApexRenderer final : AsyncVk {
#define DECL(fn) PFN_vk##fn vk##fn = nullptr;
    APEX_INST_FNS(DECL)
    APEX_DEV_FNS(DECL)
#undef DECL
    // Loaded as core vkCmdPushDescriptorSet on 1.4 or vkCmdPushDescriptorSetKHR on 1.3 / --vk-base-tier.
    PFN_vkCmdPushDescriptorSet vkCmdPushDescriptorSet = nullptr;
    // Optional Vulkan 1.4 / QCOM / KHR function pointers
    PFN_vkCopyMemoryToImage pCopyMemoryToImage = nullptr;
    PFN_vkTransitionImageLayout pTransitionImageLayout = nullptr;
    PFN_vkCmdBindTileMemoryQCOM pCmdBindTileMemoryQCOM = nullptr;
    PFN_vkGetDynamicRenderingTilePropertiesQCOM pGetDynamicRenderingTilePropertiesQCOM = nullptr;
    PFN_vkWaitForPresentKHR pWaitForPresent = nullptr;
    PFN_vkWaitForPresent2KHR pWaitForPresent2 = nullptr;
    PFN_vkGetCalibratedTimestampsKHR pGetCalibratedTimestamps = nullptr;
    PFN_vkGetMemoryHostPointerPropertiesEXT pGetMemoryHostPointerProperties = nullptr;

    HMODULE dll = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue gfxQueue = VK_NULL_HANDLE;
    VkQueue computeQueue = VK_NULL_HANDLE;
    uint32_t gfxFamily = 0;
    uint32_t computeFamily = 0;
    bool hasDedicatedCompute = false;

    Caps caps{};
    Config cfg{};
    VkFormat swapFmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkColorSpaceKHR swapSpace = VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
    VkPresentModeKHR activePresentMode = VK_PRESENT_MODE_FIFO_KHR;
    VkPhysicalDeviceMemoryProperties memProps{};

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    struct SwapImage {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkSemaphore renderFinished = VK_NULL_HANDLE;
        bool initialized = false;
    };
    std::vector<SwapImage> swapImages;

#ifdef _WIN32
    // r43 Step 4: Windows-only zero-copy DXGI Flip-Model presenter (opt-in --vk-win-presenter dxgi).
    // Renders directly into imported DXGI FLIP_DISCARD backbuffers (R16G16B16A16_SFLOAT HDR or
    // R8G8B8A8_UNORM SDR — both preserve Adreno UBWC!), synchronizing via shared ID3D12Fence ->
    // ID3D12CommandQueue::Wait + IDXGISwapChain3::Present1(1, 0) with zero GPU command lists on
    // the DXGI present queue and native GetFrameLatencyWaitableObject() depth-2 pacing.
    struct DxgiWinPresenter {
        bool active = false;
        ComPtr<IDXGIFactory4> factory;
        ComPtr<ID3D12CommandQueue> presentQueue;
        ComPtr<IDXGISwapChain3> sc3;
        ComPtr<IDCompositionDevice> dcompDev;
        ComPtr<IDCompositionTarget> dcompTarget;
        ComPtr<IDCompositionVisual> dcompVisual;
        ComPtr<ID3D12Fence> presentFence;
        HANDLE waitObj = nullptr;
        std::vector<ComPtr<ID3D12Resource>> backBuffers;
        std::vector<VkDeviceMemory> importedMems;
        VkSemaphore presentSem = VK_NULL_HANDLE;
        uint64_t presentSeq = 0;
        bool waitConsumedForFrame = false;
    } dxgiWin;

    void destroyDxgiPresenter() {
        if (dev) {
            for (auto& si : swapImages) {
                if (si.view) { vkDestroyImageView(dev, si.view, nullptr); si.view = VK_NULL_HANDLE; }
                if (dxgiWin.active || !dxgiWin.importedMems.empty()) {
                    if (si.image) { vkDestroyImage(dev, si.image, nullptr); si.image = VK_NULL_HANDLE; }
                }
                if (si.renderFinished) { vkDestroySemaphore(dev, si.renderFinished, nullptr); si.renderFinished = VK_NULL_HANDLE; }
            }
            for (auto m : dxgiWin.importedMems) {
                if (m) vkFreeMemory(dev, m, nullptr);
            }
            if (dxgiWin.presentSem) {
                vkDestroySemaphore(dev, dxgiWin.presentSem, nullptr);
                dxgiWin.presentSem = VK_NULL_HANDLE;
            }
        }
        dxgiWin.importedMems.clear();
        swapImages.clear();
        dxgiWin.backBuffers.clear();
        if (dxgiWin.waitObj) { CloseHandle(dxgiWin.waitObj); dxgiWin.waitObj = nullptr; }
        if (dxgiWin.dcompVisual) dxgiWin.dcompVisual->SetContent(nullptr);
        if (dxgiWin.dcompTarget) dxgiWin.dcompTarget->SetRoot(nullptr);
        if (dxgiWin.dcompDev) dxgiWin.dcompDev->Commit();
        dxgiWin.dcompVisual.Reset();
        dxgiWin.dcompTarget.Reset();
        dxgiWin.dcompDev.Reset();
        dxgiWin.sc3.Reset();
        dxgiWin.presentFence.Reset();
        dxgiWin.presentQueue.Reset();
        dxgiWin.factory.Reset();
        dxgiWin.presentSeq = 0;
        dxgiWin.waitConsumedForFrame = false;
        dxgiWin.active = false;
    }

    bool tryInitDxgiPresenter(HWND hwnd, ID3D11Device* d3d11) {
        if (cfg.win_presenter != WinPresenter::Dxgi) return false;
        if (cfg.enable_framewarp) {
            std::fprintf(stderr, "[vk-apex] --vk-win-presenter dxgi is incompatible with --vk-framewarp; falling back to vkswapchain\n");
            return false;
        }
        if (!d3d12Dev || !d3d11 || !hwnd) {
            std::fprintf(stderr, "[vk-apex] --vk-win-presenter dxgi missing D3D12/D3D11/HWND; falling back to vkswapchain\n");
            return false;
        }
        try {
            hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&dxgiWin.factory)), "CreateDXGIFactory1(dxgiWin)");
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            hr_check(d3d12Dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&dxgiWin.presentQueue)), "CreateCommandQueue(dxgiWin)");

            // Adreno X2-90 UBWC contract: HDR R16G16B16A16_FLOAT (41,836,544 B) and SDR R8G8B8A8_UNORM
            // (20,918,272 B) both preserve full UBWC across external Vulkan import. Never use BGRA8 here!
            const DXGI_FORMAT dFmt = cfg.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
            const VkFormat vFmt = cfg.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
            const UINT nBuf = 3u;
            const bool wantWaitable = (cfg.present_wait_depth > 0);

            DXGI_SWAP_CHAIN_DESC1 scd{};
            scd.Width = width;
            scd.Height = height;
            scd.Format = dFmt;
            scd.SampleDesc.Count = 1;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount = nBuf;
            scd.Scaling = DXGI_SCALING_STRETCH;
            scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            if (wantWaitable) scd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

            ComPtr<IDXGISwapChain1> sc1;
            hr_check(dxgiWin.factory->CreateSwapChainForComposition(
                         dxgiWin.presentQueue.Get(), &scd, nullptr, &sc1),
                     "CreateSwapChainForComposition(dxgiWin)");
            hr_check(sc1.As(&dxgiWin.sc3), "IDXGISwapChain3(dxgiWin)");
            if (cfg.hdr) {
                UINT csSup = 0;
                if (FAILED(dxgiWin.sc3->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &csSup)) ||
                    (csSup & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == 0 ||
                    FAILED(dxgiWin.sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709))) {
                    throw std::runtime_error("DXGI HDR G10_NONE_P709 color space unsupported");
                }
            }
            if (wantWaitable) {
                const UINT depth = UINT(std::clamp(cfg.present_wait_depth, 1, 2));
                hr_check(dxgiWin.sc3->SetMaximumFrameLatency(depth), "SetMaximumFrameLatency(dxgiWin)");
                dxgiWin.waitObj = dxgiWin.sc3->GetFrameLatencyWaitableObject();
                if (!dxgiWin.waitObj) throw std::runtime_error("GetFrameLatencyWaitableObject returned null");
            }

            ComPtr<IDXGIDevice> d11Dxgi;
            hr_check(d3d11->QueryInterface(IID_PPV_ARGS(&d11Dxgi)), "IDXGIDevice(dxgiWin)");
            hr_check(DCompositionCreateDevice(d11Dxgi.Get(), IID_PPV_ARGS(&dxgiWin.dcompDev)), "DCompositionCreateDevice(dxgiWin)");
            hr_check(dxgiWin.dcompDev->CreateTargetForHwnd(hwnd, TRUE, &dxgiWin.dcompTarget), "CreateTargetForHwnd(dxgiWin)");
            hr_check(dxgiWin.dcompDev->CreateVisual(&dxgiWin.dcompVisual), "CreateVisual(dxgiWin)");
            hr_check(dxgiWin.dcompVisual->SetContent(sc1.Get()), "SetContent(dxgiWin)");
            hr_check(dxgiWin.dcompTarget->SetRoot(dxgiWin.dcompVisual.Get()), "SetRoot(dxgiWin)");
            hr_check(dxgiWin.dcompDev->Commit(), "DComp Commit(dxgiWin)");

            // Shared timeline fence: Vulkan signals presentSem -> D3D12 presentQueue->Wait -> Present1
            hr_check(d3d12Dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&dxgiWin.presentFence)), "CreateFence(dxgiWin)");
            NtHandle fenceNt;
            hr_check(d3d12Dev->CreateSharedHandle(dxgiWin.presentFence.Get(), nullptr, GENERIC_ALL, nullptr, &fenceNt.value),
                     "CreateSharedHandle(dxgiWin fence)");
            VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
            VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
            vk_check(vkCreateSemaphore(dev, &smci, nullptr, &dxgiWin.presentSem), "vkCreateSemaphore(dxgiWin)");
            VkImportSemaphoreWin32HandleInfoKHR isi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
            isi.semaphore = dxgiWin.presentSem;
            isi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
            isi.handle = fenceNt.value;
            vk_check(vkImportSemaphoreWin32HandleKHR(dev, &isi), "vkImportSemaphoreWin32HandleKHR(dxgiWin)");

            // Import all 3 DXGI backbuffers zero-copy into Vulkan as COLOR_ATTACHMENT (+ TRANSFER_SRC in verifyMode)
            dxgiWin.backBuffers.resize(nBuf);
            dxgiWin.importedMems.resize(nBuf, VK_NULL_HANDLE);
            swapImages.resize(nBuf);
            for (UINT i = 0; i < nBuf; ++i) {
                hr_check(dxgiWin.sc3->GetBuffer(i, IID_PPV_ARGS(&dxgiWin.backBuffers[i])), "GetBuffer(dxgiWin)");
                NtHandle bbNt;
                hr_check(d3d12Dev->CreateSharedHandle(dxgiWin.backBuffers[i].Get(), nullptr, GENERIC_ALL, nullptr, &bbNt.value),
                         "CreateSharedHandle(dxgiWin bb)");
                VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
                vk_check(vkGetMemoryWin32HandlePropertiesKHR(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, bbNt.value, &hprops),
                         "vkGetMemoryWin32HandlePropertiesKHR(dxgiWin)");
                VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
                emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
                VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
                ici.imageType = VK_IMAGE_TYPE_2D;
                ici.format = vFmt;
                ici.extent = {width, height, 1};
                ici.mipLevels = 1;
                ici.arrayLayers = 1;
                ici.samples = VK_SAMPLE_COUNT_1_BIT;
                ici.tiling = VK_IMAGE_TILING_OPTIMAL;
                ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (verifyMode ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u);
                ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                vk_check(vkCreateImage(dev, &ici, nullptr, &swapImages[i].image), "vkCreateImage(dxgiWin)");

                VkMemoryRequirements req{};
                vkGetImageMemoryRequirements(dev, swapImages[i].image, &req);
                const uint32_t mt = findMemType(req.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (mt == UINT32_MAX) throw std::runtime_error("no device-local memory type for DXGI backbuffer import");
                VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
                dai.image = swapImages[i].image;
                VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
                imi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
                imi.handle = bbNt.value;
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
                mai.allocationSize = req.size;
                mai.memoryTypeIndex = mt;
                vk_check(vkAllocateMemory(dev, &mai, nullptr, &dxgiWin.importedMems[i]), "vkAllocateMemory(dxgiWin)");
                vk_check(vkBindImageMemory(dev, swapImages[i].image, dxgiWin.importedMems[i], 0), "vkBindImageMemory(dxgiWin)");

                VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                ivci.image = swapImages[i].image;
                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                ivci.format = vFmt;
                ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vk_check(vkCreateImageView(dev, &ivci, nullptr, &swapImages[i].view), "vkCreateImageView(dxgiWin)");
            }

            swapFmt = vFmt;
            activePresentMode = VK_PRESENT_MODE_FIFO_KHR;
            presentId = 0;
            lastRealPresentId = 0;
            prevRealPresentId = 0;
            lastWaitPresentId = 0;
            lastPacedWaitId = 0;
            lastBeforeCaptureWaitMs = 0.0;
            dxgiWin.presentSeq = 0;
            dxgiWin.waitConsumedForFrame = false;
            dxgiWin.active = true;
            return true;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[vk-apex] --vk-win-presenter dxgi unavailable (%s); falling back to vkswapchain\n", e.what());
            destroyDxgiPresenter();
            swapFmt = cfg.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_B8G8R8A8_UNORM;
            return false;
        }
    }

    bool waitDxgiLatencySliced(bool& didWait, bool& aborted, double& outWaitMs) {
        didWait = false;
        aborted = false;
        outWaitMs = 0.0;
        if (!dxgiWin.active || !dxgiWin.waitObj || dxgiWin.waitConsumedForFrame) return true;
        const double tw0 = nowMs();
        constexpr double kBudgetMs = 250.0;
        DWORD wr = WAIT_TIMEOUT;
        for (;;) {
            if (stopRequested && stopRequested()) {
                aborted = true;
                return false;
            }
            const double rem = kBudgetMs - (nowMs() - tw0);
            const DWORD slice = (rem <= 0.0) ? 0u : DWORD(std::min<double>(10.0, std::ceil(rem)));
            wr = WaitForSingleObject(dxgiWin.waitObj, slice);
            didWait = true;
            if (wr == WAIT_OBJECT_0 || wr != WAIT_TIMEOUT) break;
            if ((nowMs() - tw0) >= kBudgetMs) break;
        }
        if (didWait) {
            ++presentWaitCalls;
            if (wr == WAIT_OBJECT_0) {
                dxgiWin.waitConsumedForFrame = true;
            } else {
                ++presentWaitTimeouts;
            }
            outWaitMs = std::max(0.0, nowMs() - tw0);
            pushRingSample(presentWaitSamples, presentWaitWriteIdx, outWaitMs);
            if (outWaitMs > presentWaitMaxMs) presentWaitMaxMs = outWaitMs;
            if (outWaitMs > 5.0) ++presentWaitOver5Ms;
            if (outWaitMs > 40.0) ++presentWaitOver40Ms;
        }
        return wr == WAIT_OBJECT_0 || wr == WAIT_TIMEOUT;
    }
#endif

    VkCommandPool gfxPool = VK_NULL_HANDLE;
    VkCommandPool computePool = VK_NULL_HANDLE;
    VkPipelineCache pipeCache = VK_NULL_HANDLE;
    VkSampler boxSampler = VK_NULL_HANDLE;
    VkSampler linSampler = VK_NULL_HANDLE;

    // Zero descriptor pools: pure VK_KHR_push_descriptor layouts!
    VkDescriptorSetLayout proxySetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout ionLiftSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout flowSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout flowCatchupSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout drawSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout warpSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout proxyPipeLayout = VK_NULL_HANDLE;
    VkPipelineLayout ionLiftPipeLayout = VK_NULL_HANDLE;
    VkPipelineLayout flowPipeLayout = VK_NULL_HANDLE;
    VkPipelineLayout flowCatchupPipeLayout = VK_NULL_HANDLE;
    VkPipelineLayout drawPipeLayout = VK_NULL_HANDLE;
    VkPipelineLayout warpPipeLayout = VK_NULL_HANDLE;
    VkPipeline proxyPipe = VK_NULL_HANDLE;
    VkPipeline ionLiftPipe = VK_NULL_HANDLE;
    VkPipeline flowPipe = VK_NULL_HANDLE;
    VkPipeline flowCatchupPipe = VK_NULL_HANDLE;
    VkPipeline flowCatchup8x8Pipe = VK_NULL_HANDLE;
    VkPipeline drawPipe = VK_NULL_HANDLE;
    VkPipeline warpPipe = VK_NULL_HANDLE;

    struct LiftPC {
        int gridW = 0, gridH = 0, fieldW = 0, fieldH = 0;
        int yOffset = 0, customCond = 0;
        float invScale = 1.0f, inZp = 0.0f;
        float invWp = 1.0f, style = 0.0f, tone = 1.0f, structure = 1.0f;
    };
    static_assert(sizeof(LiftPC) == 48);

    // On-chip 15.625 MiB Adreno GMEM tile memory allocation (shared cleanly per submit!)
    VkDeviceMemory tileMem = VK_NULL_HANDLE;
    VkDeviceSize tileMemBytes = 0;
    bool compactInTileMem = false;
    bool flowInTileMem = false;

    // D3D11 / D3D12 interop for zero-copy WGC frame handoff
    ComPtr<ID3D11Device5> d3d11Dev5;
    ComPtr<ID3D11DeviceContext4> d3d11Ctx4;
    ComPtr<ID3D12Device> d3d12Dev;
    ComPtr<ID3D11Fence> captureFenceD3D;
    VkSemaphore captureSem = VK_NULL_HANDLE;
    VkSemaphore proxyDoneSem = VK_NULL_HANDLE;
    VkSemaphore stepDoneSem = VK_NULL_HANDLE;
    VkSemaphore drawDoneSem = VK_NULL_HANDLE;
    VkSemaphore captureMarkerSem = VK_NULL_HANDLE;
    HANDLE captureMarkerEvent = nullptr;
    std::atomic<uint64_t> captureMarkerSeq{0};
    std::atomic<uint64_t> captureMarkerCompleted{0};
    uint64_t captureSeq = 0;
    uint64_t proxySeq = 0;
    uint64_t stepSeq = 0;
    uint64_t drawSeq = 0;
    bool lastProxyOnGfx = false;
    bool lastStepOnGfx = false;
    uint64_t presentId = 0;
    uint64_t lastRealPresentId = 0;
    uint64_t prevRealPresentId = 0;
    uint64_t lastWaitPresentId = 0;
    uint64_t lastPacedWaitId = 0;
    uint64_t paceBeforeCaptureWaits = 0;
    uint64_t paceBeforeCaptureSkippedInPresent = 0;
    uint64_t drawFenceWaits = 0;
    uint64_t drawFenceAlreadyReady = 0;
    std::vector<double> drawFenceWaitSamples;
    size_t drawFenceWaitWriteIdx = 0;
    hexen::vk_contention::DrawLateDepth1Policy drawLateDepth1;
    uint64_t drawLateDepth1Waits = 0;
    uint64_t proxyPiggybackedCount = 0;
    uint64_t proxyEarlyCount = 0;
    double lastBeforeCaptureWaitMs = 0.0;
    hexen::vk_flow_steps::Engine flowStepsEngine;
    bool flowStepsActive = false;
    bool flowCatchupActive = false;
    bool flowStepsSuspended = false;
    bool flowStepsRunning() const { return flowStepsActive && !flowStepsSuspended; }
    bool flowCatchupRunning() const { return flowCatchupActive && !flowStepsSuspended; }
    bool inlineFlowStepsActive() const { return cfg.inline_gpu_flow_step && flowStepsRunning() && !verifyMode; }
    // Up to 4 most recent submitted short steps (index 0 = newest .. index 3 = oldest) for --flow-catchup.
    uint32_t recentStepSlots[4]{0, 0, 0, 0};
    uint64_t recentStepTickets[4]{0, 0, 0, 0};
    int recentStepCount = 0;
    void pushRecentStep(uint32_t stepSlot, uint64_t ticket) {
        recentStepSlots[3] = recentStepSlots[2];
        recentStepSlots[2] = recentStepSlots[1];
        recentStepSlots[1] = recentStepSlots[0];
        recentStepTickets[3] = recentStepTickets[2];
        recentStepTickets[2] = recentStepTickets[1];
        recentStepTickets[1] = recentStepTickets[0];
        recentStepSlots[0] = stepSlot;
        recentStepTickets[0] = ticket;
        recentStepCount = std::min(4, recentStepCount + 1);
    }

    uint32_t width = 0, height = 0;
    uint32_t grid1W = 0, grid1H = 0, grid2W = 0, grid2H = 0;
    uint32_t compactW = 0, compactH = 0;
    uint32_t flowW = 0, flowH = 0;
    uint32_t flowImgW = 0, flowImgH = 0;
    uint32_t gridBytes = 0;
    bool verifyMode = false;
    Clocks* clocks = nullptr;

    VkQueryPool queryPool = VK_NULL_HANDLE;
    double tickMs = 0.0, qpcMs = 0.0;
    uint64_t tsMask = ~0ull;

    struct ImageObj {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        bool external = false;
        bool inTileHeap = false;
        bool initialized = false;
    };
    struct BufferObj {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* mapped = nullptr;
        void* hostOwnedPtr = nullptr;
        bool externalBorrowed = false;
        bool vkMapped = false;
        bool vkMappedSamePtr = false;
        VkDeviceSize size = 0;
        uint32_t supportedMemTypeBits = 0;
        uint32_t memTypeIndex = UINT32_MAX;
        bool hostVisible = false;
        bool hostCached = false;
        bool hostCoherent = false;
    };

    // Zero-Copy Adreno -> Hexagon V81 ION Lift ring state (VK_EXT_external_memory_host)
    BufferObj ionNoiseBuf;
    BufferObj ionWeightsBuf;
    std::array<BufferObj, 3> ionOutBufs;
    int ionSlotCount = 0;
    LiftPC ionBasePC{};
    bool ionLiftReady = false;
    int armedIonSlot = -1;
    hexen::vk_ion::SlotToken armedIonToken{};
    LiftPC armedIonPC{};
    std::atomic<int> pickedIonSlot{-1};
    hexen::vk_ion::SlotToken pickedIonToken{};
    std::atomic<double> lastIonLiftMs{0.0};

    // Zero-history Vulkan Slipstream Framewarp resources (allocated only when cfg.enable_framewarp).
    VkCommandBuffer fillCmd = VK_NULL_HANDLE;
    VkFence fillFence = VK_NULL_HANDLE;
    VkSemaphore fillImageAvail = VK_NULL_HANDLE;
    BufferObj fillUbo;
    BufferObj foveaUbo;
    foveated::GpuWarp foveaState{};
    int fillSlot = -1;
    bool hasFillTs = false;
    bool lastVerifyWasFill = false;
    Frame lastDrawnFrame{};
    std::atomic<double> lastRealGpuMs{0.0};
    std::atomic<double> lastProxyGpuMs{0.0};
    std::atomic<double> lastFillGpuMs{0.0};
    std::atomic<double> lastProxyServiceMs{0.0};
    std::atomic<double> lastDrawServiceMs{0.0};
    std::atomic<double> lastDrawQueueWaitMs{-1.0};
    std::atomic<int64_t> lastPresentStartQpc{0};
    std::atomic<double> lastPresentStartWallMs{0.0};
    hexen::vk_clock::CalibratedClock drawClock;
    bool drawClockForceRefresh = false;
    struct DrawObsItem {
        uint64_t ticket = 0;
        double submitWallMs = 0.0;
    };
    std::thread drawObsThread;
    std::mutex drawObsMu;
    std::condition_variable drawObsCv;
    std::deque<DrawObsItem> drawObsQueue;
    bool drawObsQuit = false;
    std::mutex drawHostCompleteMu;
    std::unordered_map<uint64_t, double> drawHostCompleteMap;
    std::thread markerObsThread;
    std::mutex markerObsMu;
    std::condition_variable markerObsCv;
    uint64_t markerObsPendingSeq = 0;
    bool markerObsQuit = false;
    std::array<double, 4> recentRetiredS2g{{-1.0, -1.0, -1.0, -1.0}};
    static constexpr uint32_t kSlotQueries = 14u;
    static constexpr uint32_t kFillQBase = kSlotQueries * 3u;
    uint64_t autoOnTransitions = 0;
    uint64_t autoOffTransitions = 0;
    bool dynamicSingleSubmit = false;
    std::unique_ptr<hexen::vk_input::InputProducer> inputProducer;
    bool dx12InputActive = false;
    std::atomic<bool> dx12DisabledFatal{false};
    std::atomic<double> dx12CooldownUntilMs{0.0};
    std::atomic<uint64_t> dx12Fallbacks{0};
    std::atomic<uint64_t> dx12CooldownSkips{0};
    std::atomic<uint64_t> dx12TimeoutsExtra{0};
    std::atomic<uint64_t> dx12AsyncDrawWaitMs{6};
    std::atomic<uint64_t> dx12LateDrawFallbacks{0};
    std::mutex dx12CooldownMu;
    uint64_t dx12LastCooldownTicket = 0;
    uint64_t dx12SubmitAttemptCount = 0;
    uint64_t captureFrameSeq = 0;
    bool dx12FaultInjectedOnce = false;

    // r35 Step 8: Deduplicate cooldown triggers per DX12 ticket so one stuck job noticed by both
    // the main-thread poll/retireLeases and dx12ObsThread starts the cooldown and counts ONCE!
    void tripDx12Cooldown(bool fatal, uint64_t ticket = 0) {
        std::lock_guard<std::mutex> lk(dx12CooldownMu);
        if (!fatal && ticket > 0 && ticket == dx12LastCooldownTicket) {
            return;
        }
        if (ticket > 0) {
            dx12LastCooldownTicket = ticket;
        }
        dx12Fallbacks.fetch_add(1, std::memory_order_relaxed);
        if (fatal) {
            dx12DisabledFatal.store(true, std::memory_order_release);
            dx12InputActive = false;
        } else {
            const double until = nowMs() + std::max(500.0, cfg.dx12_cooldown_ms);
            double prev = dx12CooldownUntilMs.load(std::memory_order_acquire);
            while (until > prev && !dx12CooldownUntilMs.compare_exchange_weak(
                       prev, until, std::memory_order_release, std::memory_order_acquire)) {}
        }
    }

    bool isDx12InCooldown() const {
        const double until = dx12CooldownUntilMs.load(std::memory_order_acquire);
        return until > 0.0 && nowMs() < until;
    }

    bool isDx12TicketDone(uint64_t ticket) const {
        if (ticket == 0 || !inputProducer || dx12DisabledFatal.load(std::memory_order_acquire)) return true;
        return inputProducer->is_ticket_done(ticket);
    }

    bool shouldInjectDx12Fault(hexen::vk_input::FaultInject kind) {
        if (cfg.dx12_fault_inject != kind || dx12FaultInjectedOnce) return false;
        if (dx12SubmitAttemptCount < uint64_t(cfg.dx12_fault_after_frames)) return false;
        dx12FaultInjectedOnce = true;
        return true;
    }

    // Direct zero-copy WGC D3D11 -> Vulkan import cache & lease retirement (eliminates 41.5 MiB
    // Node-0 CopySubresourceRegion on live Window WGC HDR/SDR surfaces; falls back cleanly to
    // s.srcImg copy when a texture lacks SHARED_NTHANDLE or direct import is unavailable).
    struct WgcExport final : IUnknown {
        std::atomic<ULONG> refs{1};
        NtHandle handle;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override {
            const auto count = --refs;
            if (!count) delete this;
            return count;
        }
    };
    struct WgcImport {
        ImageObj img;
        ComPtr<WgcExport> token;
        ComPtr<ID3D12Resource> d3d12;
        uint32_t w = 0, h = 0;
    };
    std::array<WgcImport, 4> wgcImports{};
    struct WgcLease {
        int slot = -1;
        uint64_t proxyTicket = 0;
        uint64_t dx12Ticket = 0;
        VkImage image = VK_NULL_HANDLE;
        bool drawSubmitted = false;
        std::function<void()> close;
    };
    std::deque<WgcLease> wgcLeases;
    unsigned wgcCredits = 2;
    bool directWgcUnsupported = false;
    bool directWgcSmallPool = false;

    struct Slot {
        // WGC source image (either shared D3D12->Vulkan copy slot OR direct WGC import)
        ComPtr<ID3D12Resource> d3d12Src;
        ComPtr<ID3D11Texture2D> d3d11Src;
        ID3D12Resource* activeD3d12Src = nullptr;
        ImageObj srcImg;
        VkImage activeSrcImage = VK_NULL_HANDLE;
        VkImageView activeSrcView = VK_NULL_HANDLE;
        int originX = 0, originY = 0;
        bool usingDirectWgc = false;
        uint64_t captureSeq = 0;
        uint64_t frameSeq = 0;
        // Step 3 split state:
        //   drawUsesDx12Compact : selects compactHostImg vs compactImg in flow/reconstruct/warp ONLY.
        //   dx12JobSubmitted    : true if this frame submitted a DX12 compute job.
        //   dx12InFlightTicket  : tracks unfinished DX12 job lifetime for leases, slot reuse & NPU (never zeroed on late poll/timeout!).
        bool drawUsesDx12Compact = false;
        bool dx12JobSubmitted = false;
        uint64_t dx12InFlightTicket = 0;
        double dx12SubmitWallMs = 0.0;
        bool dx12StuckReported = false;
        void* dx12HostPtr = nullptr;
        bool compactNeedsCopyFromUma = false;
        double drawSubmitWallMs = 0.0;
        uint64_t drawSubmitHostTick = 0;
        double drawCaptureWallMs = 0.0;
        bool drawHasSourceToPickup = false;
        double drawSourceToPickupMs = 0.0;
        double drawLaWaitMs = 0.0;
        int64_t drawPresentQpc = 0;
        uint64_t drawWatchTicket = 0;
        hexen::late_apex::DrawMetaTag drawMeta{};
        ImageObj compactImg;     // Pure Vulkan compact proxy (always UBWC / GMEM tile-eligible!)
        ImageObj compactHostImg; // Dedicated host-upload target only when DX12 input producer is active
        ImageObj flowImg;        // Always GMEM tile heap when tile_memory_heap active!
        int activeCorrSlot = 0;  // Index into 4-slot immutable corrRingImgs[4]
        bool pendingStageUpload = false;
        BufferObj umaProxy;  // Host-cached UMA or VK_EXT_external_memory_host zero-copy ION proxy output!
        BufferObj gridStage; // Fallback staging buffer only if host_image_copy unavailable
        BufferObj flowReadback; // r37 Step 1: flowImg readback buffer (allocated ONLY when cfg.eval_flow_readback)
        uint64_t flowReadbackSeq = 0;
        uint32_t flowReadbackW = 0, flowReadbackH = 0;
        bool hasFlowReadback = false;
        bool flowReadbackRan = false;
        VkCommandBuffer proxyCmd = VK_NULL_HANDLE;
        VkCommandBuffer stepCmd = VK_NULL_HANDLE;
        VkCommandBuffer stepGfxCmd = VK_NULL_HANDLE;
        VkCommandBuffer drawCmd = VK_NULL_HANDLE;
        VkFence drawFence = VK_NULL_HANDLE;
        uint64_t drawSubmitSeq = 0;
        VkSemaphore imageAvail = VK_NULL_HANDLE;
        uint64_t proxyTicket = 0;
        double captureWallMs = 0.0;
        double proxySubmitWallMs = 0.0;
        uint64_t proxySubmitHostTick = 0;
        bool proxyWasPiggybacked = false;
        uint64_t stepTicket = 0;
        uint32_t stepRingSlot = 0;
        uint32_t stepTileCount = 0;
        bool stepProduced = false;
        bool stepInlineInDraw = false;
        bool hasStepTs = false;
        uint64_t uploadedVersion = 0;
        std::function<void()> leaseRelease;
        bool proxyRecorded = false;
        bool hasTimestamps = false;
        bool hasProxyTs = false;
        bool hasFlowTs = false;
        bool hasIonLiftTs = false;
        int ionSlot = -1;
        hexen::vk_ion::SlotToken ionToken{};
        LiftPC ionPC{};
        double uploadCpuMs = 0.0;
        double submitCpuMs = 0.0;
    } slots[3];

    // r41 Step 2 (Candidate A): 4-slot versioned immutable correction resource ring decoupled from
    // the 3 draw slots. Eliminates redundant per-draw-slot vkCopyMemoryToImage uploads and enforces
    // strict GPU reader fence retirement before any slot overwrite.
    struct CorrImgPair {
        ImageObj guideImg;
        ImageObj editImg;
    };
    CorrImgPair corrRingImgs[4]{};
    hexen::late_apex::CorrectionRing<4> corrRing;
    int lastResidentGuideSlot = 0;
    uint64_t fillSubmitSeq = 0;
    uint64_t completedDrawSeq = 0;

    uint64_t refreshCompletedDrawSeq() {
        if (!dev) return completedDrawSeq;
        uint64_t minInFlight = UINT64_MAX;
        for (int i = 0; i < 3; ++i) {
            if (slots[i].drawSubmitSeq > 0 && slots[i].drawFence &&
                vkGetFenceStatus(dev, slots[i].drawFence) != VK_SUCCESS) {
                minInFlight = std::min(minInFlight, slots[i].drawSubmitSeq);
            }
        }
        if (fillSubmitSeq > 0 && fillFence &&
            vkGetFenceStatus(dev, fillFence) != VK_SUCCESS) {
            minInFlight = std::min(minInFlight, fillSubmitSeq);
        }
        const uint64_t done = (minInFlight == UINT64_MAX) ? drawSubmitCounter : (minInFlight - 1u);
        if (done > completedDrawSeq) completedDrawSeq = done;
        return completedDrawSeq;
    }

    int curSlot = 0;
    int pendingDrawSlot = -1;
    uint64_t pendingFlowReadbackSeq = 0;
    int lastDrawnSlot = -1;
    int prevDrawnSlot = -1;
    uint64_t realPresentsCompleted = 0;
    uint64_t presentWaitCalls = 0;
    uint64_t presentWaitTimeouts = 0;
    uint64_t presentFenceFallbackWaits = 0;
    double presentWaitMaxMs = 0.0;
    uint64_t presentWaitOver5Ms = 0;
    uint64_t presentWaitOver40Ms = 0;
    double presentAcquireMaxMs = 0.0;
    uint64_t presentAcquireOver5Ms = 0;
    uint64_t presentAcquireOver40Ms = 0;
    uint64_t dx12WaitCalls = 0;
    double dx12WaitMaxMs = 0.0;
    uint64_t dx12WaitOver5Ms = 0;
    uint64_t dx12WaitOver40Ms = 0;
    std::vector<double> presentWaitSamples;
    double armedFrameCaptureWallMs = 0.0;
    bool armedHasSourceToPickup = false;
    double armedSourceToPickupMs = 0.0;
    double armedDrawLaWaitMs = 0.0;
    std::atomic<double> lastDrawTotalSlackMs{-1.0};
    std::mutex drawSlackMu;
    std::vector<DrawSlackSample> retiredDrawSlackSamples;
    std::vector<FrameStageSplitSample> frameStageSplit;
    std::vector<uint64_t> frameStageTickets;
    hexen::late_apex::ShadowTracker* lateApexShadow = nullptr;
    hexen::late_apex::DrawMetaTag armedDrawMeta{};
    std::string lateApexCapsSummary;
    std::vector<double> presentAcquireSamples;
    std::vector<double> dx12WaitSamples;
    std::vector<double> presentCallSamples;
    size_t presentWaitWriteIdx = 0;
    size_t presentAcquireWriteIdx = 0;
    size_t dx12WaitWriteIdx = 0;
    size_t presentCallWriteIdx = 0;
    LastPresentWaitTimes lastPresentWaits{};
    // r42 Step 4: O(1) ring buffers for per-frame capture -> submit sub-stage breakdown
    // (sorted only once at session flush inside c2s_breakdown_stats()).
    std::vector<double> c2sEntrySamples;
    std::vector<double> c2sPresWaitSamples;
    std::vector<double> c2sDx12WaitSamples;
    std::vector<double> c2sAcquireSamples;
    std::vector<double> c2sSelectWaitSamples;
    std::vector<double> c2sUploadSamples;
    std::vector<double> c2sRecordSamples;
    std::vector<double> c2sSubmitOnlySamples;
    std::vector<double> c2sTotalSamples;
    size_t c2sWriteIdx = 0;

    static C2SStageStat summarizeC2S(const std::vector<double>& src) {
        C2SStageStat st{};
        if (src.empty()) return st;
        double sum = 0.0;
        size_t over10 = 0;
        for (double v : src) {
            sum += v;
            if (v > 10.0) ++over10;
        }
        st.mean_ms = sum / double(src.size());
        st.over10_pct = 100.0 * double(over10) / double(src.size());
        samplePctPair(src, st.p50_ms, st.p95_ms);
        return st;
    }

    static void pushRingSample(std::vector<double>& buf, size_t& idx, double val) {
        constexpr size_t kMax = 4096;
        if (!(std::isfinite(val) && val >= 0.0 && val < 2000.0)) return;
        if (buf.size() < kMax) buf.push_back(val);
        else buf[idx % kMax] = val;
        ++idx;
    }

    static void samplePctPair(const std::vector<double>& src, double& outP50, double& outP95) {
        if (src.empty()) { outP50 = 0.0; outP95 = 0.0; return; }
        std::vector<double> vals = src;
        std::sort(vals.begin(), vals.end());
        auto at = [&](double q) -> double {
            const size_t i = std::min(vals.size() - 1, size_t(std::ceil(q * double(vals.size()))) - 1);
            return vals[i];
        };
        outP50 = at(0.50);
        outP95 = at(0.95);
    }
    Frame pendingFrame{};
    const void* pendingGuide = nullptr;
    const void* pendingEdit = nullptr;
    uint64_t pendingVersion = 0;
    bool hasPendingDraw = false;
    BufferObj verifyReadback;
    BufferObj flowStatsBuf;
    // r37/r38 Option A: Portable 8-slot host-coherent SSBO ring for CPU-computed short steps
    // fed directly into flowCatchupPipe with ZERO extra GPU submit and ZERO stepDoneSem wait.
    // 8 slots vs max 3 in-flight draws (<= 6 bound buffers) + drawFence tracking guarantees a burst
    // of steps can never overwrite a buffer a stalled draw still reads.
    static constexpr int kCpuStepRing = 8;
    BufferObj cpuStepBufs[kCpuStepRing]{};
    CpuFlowStepMeta cpuStepMeta[kCpuStepRing]{};
    uint64_t cpuStepBoundDrawSeq[kCpuStepRing]{};
    uint64_t drawSubmitCounter = 0;
    uint32_t cpuStepTileCount = 0;
    uint32_t cpuStepWriteIdx = 0;
    int cpuStepRecent[2]{0, 0};
    int cpuStepCount = 0;
    double curCpuAlignedTimeMs = 0.0;
    double curCpuDrawTimeMs = 0.0;
    uint64_t catchupStepsGuessed = 0;
    uint64_t catchupStepsTooOld = 0;
    uint64_t catchupRingWaitSkips = 0;
    std::string queueFamiliesSummary;
    std::vector<double> catchupStepAgeSamples;
    size_t catchupStepAgeWriteIdx = 0;
    std::vector<uint8_t> verifyHostBuf;

    // Async proxy observer threads:
    //   obsThread     : watches Pure Vulkan / includeProxy proxyDoneSem (never blocked behind slow DX12 jobs!)
    //   dx12ObsThread : watches the single in-flight DX12 job (up to dx12_stuck_timeout_ms)
    // Shared delivered flag + latestDeliveredFrameSeq guarantee exact single delivery per frame & no stale overwrite.
    std::mutex obsMu;
    std::condition_variable obsCv;
    std::thread obsThread;
    HANDLE obsWakeEvent = nullptr;
    uint64_t obsSeq = 0;
    uint64_t obsRequested = 0;
    uint64_t obsFrameSeq = 0;
    int obsSlot = -1;
    hexen::vk_ion::SlotToken obsIonToken{};
    std::shared_ptr<Pickup> obsPickup;
    std::shared_ptr<std::atomic<bool>> obsDelivered;
    bool obsAfterPresentWait = false;
    bool obsQuit = false;
    std::atomic<int> obsReadingSlot{-1};
    std::exception_ptr obsErr;

    std::mutex dx12ObsMu;
    std::condition_variable dx12ObsCv;
    std::condition_variable dx12ObsIdleCv;
    std::thread dx12ObsThread;
    HANDLE dx12ObsWakeEvent = nullptr;
    uint64_t dx12ObsSeq = 0;
    uint64_t dx12ObsTicket = 0;
    uint64_t dx12ObsFrameSeq = 0;
    int dx12ObsSlot = -1;
    void* dx12ObsReadyPtr = nullptr;
    std::shared_ptr<Pickup> dx12ObsPickup;
    std::shared_ptr<std::atomic<bool>> dx12ObsDelivered;
    bool dx12ObsBusy = false;
    bool dx12ObsQuit = false;
    std::atomic<int> dx12ObsReadingSlot{-1};
    std::atomic<int> dx12ObsActiveSlot{-1};
    std::atomic<uint64_t> dx12ObsActiveTicket{0};

    std::mutex pickupInvokeMu;
    LastPickupTiming lastPickupTiming{};
    std::atomic<uint64_t> latestDeliveredFrameSeq{0};

    void pollDx12SlotsNonBlocking(int skipSlot = -1) {
        const double now = nowMs();
        for (int i = 0; i < 3; ++i) {
            if (i == skipSlot) continue;
            auto& sl = slots[i];
            if (sl.dx12InFlightTicket == 0) continue;
            if (!inputProducer || dx12DisabledFatal.load(std::memory_order_acquire)) {
                if (dx12ObsReadingSlot.load(std::memory_order_acquire) != i &&
                    dx12ObsActiveSlot.load(std::memory_order_acquire) != i) {
                    sl.dx12InFlightTicket = 0;
                }
                continue;
            }
            if (inputProducer->is_ticket_done(sl.dx12InFlightTicket)) {
                if (dx12ObsReadingSlot.load(std::memory_order_acquire) != i &&
                    dx12ObsActiveSlot.load(std::memory_order_acquire) != i) {
                    hexen::vk_input::ProducedSlot ps{};
                    try {
                        if (inputProducer->poll(i, sl.dx12InFlightTicket, ps) && ps.host_rgba16f) {
                            sl.dx12HostPtr = ps.host_rgba16f;
                            if (ps.gpu_exec_ms > 0.0 && ps.gpu_exec_ms < 200.0) {
                                lastProxyGpuMs.store(ps.gpu_exec_ms, std::memory_order_relaxed);
                            }
                        }
                    } catch (...) {}
                    sl.dx12InFlightTicket = 0;
                }
            } else if (!sl.dx12StuckReported && sl.dx12SubmitWallMs > 0.0 &&
                       (now - sl.dx12SubmitWallMs) >= double(cfg.dx12_stuck_timeout_ms)) {
                sl.dx12StuckReported = true;
                tripDx12Cooldown(false, sl.dx12InFlightTicket);
            }
        }
    }

    bool slotHasUnfinishedDx12(int idx) const {
        if (idx < 0 || idx >= 3) return false;
        if (dx12ObsReadingSlot.load(std::memory_order_acquire) == idx) return true;
        if (dx12ObsActiveSlot.load(std::memory_order_acquire) == idx) return true;
        if (slots[idx].dx12InFlightTicket > 0 && !isDx12TicketDone(slots[idx].dx12InFlightTicket)) return true;
        for (const auto& lease : wgcLeases) {
            if (lease.slot == idx && lease.dx12Ticket > 0 && !isDx12TicketDone(lease.dx12Ticket)) return true;
        }
        return false;
    }

    uint32_t findMemType(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags forbid = 0) const {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) == 0) continue;
            const auto flags = memProps.memoryTypes[i].propertyFlags;
            if ((flags & want) == want && (flags & forbid) == 0) return i;
        }
        return UINT32_MAX;
    }

    VkImageLayout steadyLayout() const {
        return caps.unified_image_layouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_GENERAL;
    }

    BufferObj makeBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, bool hostVisible, bool preferCached) {
        BufferObj b{};
        b.size = bytes;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = usage;
        bci.sharingMode = (hasDedicatedCompute && !cfg.single_submit) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        uint32_t fams[2] = {gfxFamily, computeFamily};
        if (bci.sharingMode == VK_SHARING_MODE_CONCURRENT) {
            bci.queueFamilyIndexCount = 2;
            bci.pQueueFamilyIndices = fams;
        }
        vk_check(vkCreateBuffer(dev, &bci, nullptr, &b.buf), "vkCreateBuffer");
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(dev, b.buf, &mr);

        uint32_t mt = UINT32_MAX;
        if (hostVisible) {
            if (preferCached) {
                mt = findMemType(mr.memoryTypeBits,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                if (mt == UINT32_MAX)
                    mt = findMemType(mr.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                if (mt == UINT32_MAX)
                    mt = findMemType(mr.memoryTypeBits,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                if (mt == UINT32_MAX)
                    mt = findMemType(mr.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            }
            if (mt == UINT32_MAX)
                mt = findMemType(mr.memoryTypeBits,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (mt == UINT32_MAX)
                mt = findMemType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (mt == UINT32_MAX)
                mt = findMemType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        } else {
            mt = findMemType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        }
        if (mt == UINT32_MAX) throw std::runtime_error("[vk-apex] No matching memory type for buffer");

        const auto pflags = memProps.memoryTypes[mt].propertyFlags;
        b.supportedMemTypeBits = mr.memoryTypeBits;
        b.memTypeIndex = mt;
        b.hostVisible = (pflags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        b.hostCached = (pflags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        b.hostCoherent = (pflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        vk_check(vkAllocateMemory(dev, &mai, nullptr, &b.mem), "vkAllocateMemory(buffer)");
        vk_check(vkBindBufferMemory(dev, b.buf, b.mem, 0), "vkBindBufferMemory");
        if (hostVisible) {
            vk_check(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory");
            b.vkMapped = true;
            b.vkMappedSamePtr = true;
        }
        return b;
    }

    void flushHostWrites(const BufferObj& b) const {
        if (b.mem && b.vkMapped && b.hostVisible && !b.hostCoherent) {
            VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, b.mem, 0, VK_WHOLE_SIZE};
            vkFlushMappedMemoryRanges(dev, 1, &mr);
        }
    }

    void invalidateHostReads(const BufferObj& b) const {
        if (b.mem && b.vkMapped && b.hostVisible && !b.hostCoherent) {
            VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, b.mem, 0, VK_WHOLE_SIZE};
            vkInvalidateMappedMemoryRanges(dev, 1, &mr);
        }
    }

    double nowMs() const {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return double(t.QuadPart) * qpcMs;
    }

    BufferObj makeExternalHostBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage) {
        const VkDeviceSize align = std::max<VkDeviceSize>(caps.host_ptr_alignment, 4096u);
        const VkDeviceSize alignedBytes = (bytes + align - 1) & ~(align - 1);
        void* ptr = VirtualAlloc(nullptr, size_t(alignedBytes), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!ptr) throw std::runtime_error("[vk-apex] VirtualAlloc(external_host) failed");
        std::memset(ptr, 0, size_t(alignedBytes));

        BufferObj b{};
        b.size = alignedBytes;
        b.hostOwnedPtr = ptr;
        b.mapped = ptr;

        VkExternalMemoryBufferCreateInfo emb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        emb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb};
        bci.size = alignedBytes;
        bci.usage = usage;
        bci.sharingMode = (hasDedicatedCompute && !cfg.single_submit) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        uint32_t fams[2] = {gfxFamily, computeFamily};
        if (bci.sharingMode == VK_SHARING_MODE_CONCURRENT) {
            bci.queueFamilyIndexCount = 2;
            bci.pQueueFamilyIndices = fams;
        }
        vk_check(vkCreateBuffer(dev, &bci, nullptr, &b.buf), "vkCreateBuffer(ext_host)");

        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(dev, b.buf, &mr);
        if (mr.size > alignedBytes) {
            vkDestroyBuffer(dev, b.buf, nullptr);
            VirtualFree(ptr, 0, MEM_RELEASE);
            throw std::runtime_error("[vk-apex] External host buffer requirements exceed aligned allocation");
        }
        VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        vk_check(pGetMemoryHostPointerProperties(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp),
                 "vkGetMemoryHostPointerPropertiesEXT");
        const uint32_t mask = mr.memoryTypeBits & hpp.memoryTypeBits;
        uint32_t mt = findMemType(mask,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mt == UINT32_MAX) mt = findMemType(mask, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == UINT32_MAX) mt = findMemType(mask, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mt == UINT32_MAX) mt = findMemType(mask, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (mt == UINT32_MAX) {
            vkDestroyBuffer(dev, b.buf, nullptr);
            VirtualFree(ptr, 0, MEM_RELEASE);
            throw std::runtime_error("[vk-apex] No HOST_VISIBLE memory type for VK_EXT_external_memory_host");
        }
        const auto pflags = memProps.memoryTypes[mt].propertyFlags;
        b.supportedMemTypeBits = mask;
        b.memTypeIndex = mt;
        b.hostVisible = (pflags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        b.hostCached = (pflags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        b.hostCoherent = (pflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = ptr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
        mai.allocationSize = alignedBytes;
        mai.memoryTypeIndex = mt;
        vk_check(vkAllocateMemory(dev, &mai, nullptr, &b.mem), "vkAllocateMemory(ext_host)");
        vk_check(vkBindBufferMemory(dev, b.buf, b.mem, 0), "vkBindBufferMemory(ext_host)");
        vk_check(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory(ext_host)");
        b.vkMapped = true;
        b.vkMappedSamePtr = (b.mapped == ptr);
        return b;
    }

    BufferObj importExternalIonBuffer(void* hostPtr, VkDeviceSize bytes, VkBufferUsageFlags usage) {
        const VkDeviceSize align = std::max<VkDeviceSize>(caps.host_ptr_alignment, 4096u);
        if (!hostPtr || bytes == 0 || (reinterpret_cast<uintptr_t>(hostPtr) % align) != 0 || (bytes % align) != 0) {
            throw std::runtime_error("[vk-apex] External ION pointer or size is not aligned to minImportedHostPointerAlignment");
        }
        BufferObj b{};
        b.size = bytes;
        b.externalBorrowed = true;
        b.mapped = nullptr;

        VkExternalMemoryBufferCreateInfo emb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        emb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb};
        bci.size = bytes;
        bci.usage = usage;
        bci.sharingMode = (hasDedicatedCompute && !cfg.single_submit) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        uint32_t fams[2] = {gfxFamily, computeFamily};
        if (bci.sharingMode == VK_SHARING_MODE_CONCURRENT) {
            bci.queueFamilyIndexCount = 2;
            bci.pQueueFamilyIndices = fams;
        }
        vk_check(vkCreateBuffer(dev, &bci, nullptr, &b.buf), "vkCreateBuffer(ion_ext)");

        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(dev, b.buf, &mr);
        if (mr.size > bytes) {
            vkDestroyBuffer(dev, b.buf, nullptr);
            throw std::runtime_error("[vk-apex] External ION buffer memory requirements exceed host allocation size");
        }
        VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        vk_check(pGetMemoryHostPointerProperties(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, hostPtr, &hpp),
                 "vkGetMemoryHostPointerPropertiesEXT(ion)");
        const uint32_t mask = mr.memoryTypeBits & hpp.memoryTypeBits;
        uint32_t mt = findMemType(mask,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mt == UINT32_MAX) mt = findMemType(mask, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == UINT32_MAX) mt = findMemType(mask, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mt == UINT32_MAX) mt = findMemType(mask, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (mt == UINT32_MAX) {
            vkDestroyBuffer(dev, b.buf, nullptr);
            throw std::runtime_error("[vk-apex] No HOST_VISIBLE memory type for Hexagon ION import");
        }
        const auto pflags = memProps.memoryTypes[mt].propertyFlags;
        b.supportedMemTypeBits = mask;
        b.memTypeIndex = mt;
        b.hostVisible = (pflags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        b.hostCached = (pflags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        b.hostCoherent = (pflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = hostPtr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
        mai.allocationSize = bytes;
        mai.memoryTypeIndex = mt;
        vk_check(vkAllocateMemory(dev, &mai, nullptr, &b.mem), "vkAllocateMemory(ion_ext)");
        vk_check(vkBindBufferMemory(dev, b.buf, b.mem, 0), "vkBindBufferMemory(ion_ext)");
        void* mappedPtr = nullptr;
        VkResult mapRes = vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &mappedPtr);
        if (mapRes != VK_SUCCESS || mappedPtr != hostPtr) {
            if (mapRes == VK_SUCCESS) vkUnmapMemory(dev, b.mem);
            vkDestroyBuffer(dev, b.buf, nullptr);
            vkFreeMemory(dev, b.mem, nullptr);
            b.buf = VK_NULL_HANDLE;
            b.mem = VK_NULL_HANDLE;
            throw std::runtime_error(mapRes != VK_SUCCESS
                ? "[vk-apex] vkMapMemory(ion_ext) failed"
                : "[vk-apex] vkMapMemory(ion_ext) returned aliased pointer != hostPtr");
        }
        b.mapped = mappedPtr;
        b.vkMapped = true;
        b.vkMappedSamePtr = true;
        return b;
    }

    void destroyBuffer(BufferObj& b) {
        if (!dev) return;
        if (b.vkMapped && b.mem) { vkUnmapMemory(dev, b.mem); b.vkMapped = false; b.mapped = nullptr; }
        if (b.buf) { vkDestroyBuffer(dev, b.buf, nullptr); b.buf = VK_NULL_HANDLE; }
        if (b.mem) { vkFreeMemory(dev, b.mem, nullptr); b.mem = VK_NULL_HANDLE; }
        if (b.hostOwnedPtr) { VirtualFree(b.hostOwnedPtr, 0, MEM_RELEASE); b.hostOwnedPtr = nullptr; }
        b.mapped = nullptr;
        b.externalBorrowed = false;
        b.vkMappedSamePtr = false;
        b.supportedMemTypeBits = 0;
        b.memTypeIndex = UINT32_MAX;
        b.hostVisible = b.hostCached = b.hostCoherent = false;
    }

    ImageObj makeImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                       bool useTileHeap, VkDeviceSize* tileOffset, bool allowUbwc) {
        ImageObj img{};
        const bool tryTile = useTileHeap && (tileMem != VK_NULL_HANDLE) && (tileOffset != nullptr);
        auto buildImg = [&](bool asTile) -> bool {
            VkImageCompressionControlEXT icc{VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT};
            icc.flags = VK_IMAGE_COMPRESSION_DEFAULT_EXT;

            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            if (allowUbwc && caps.image_compression_control && !asTile) ici.pNext = &icc;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = fmt;
            ici.extent = {w, h, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = usage | (asTile ? VkImageUsageFlags(VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM) : 0u);
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ici.sharingMode = (hasDedicatedCompute && !cfg.single_submit && !asTile)
                ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
            uint32_t fams[2] = {gfxFamily, computeFamily};
            if (ici.sharingMode == VK_SHARING_MODE_CONCURRENT) {
                ici.queueFamilyIndexCount = 2;
                ici.pQueueFamilyIndices = fams;
            }
            if (vkCreateImage(dev, &ici, nullptr, &img.image) != VK_SUCCESS) return false;

            VkImageMemoryRequirementsInfo2 rinfo{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, nullptr, img.image};
            VkTileMemoryRequirementsQCOM treq{VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM};
            VkMemoryRequirements2 mr2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, asTile ? &treq : nullptr};
            vkGetImageMemoryRequirements2(dev, &rinfo, &mr2);
            const auto& mr = mr2.memoryRequirements;
            if (asTile) {
                if (treq.size > 0 && (mr.memoryTypeBits & (1u << caps.qcom_tile_mem_type)) != 0) {
                    const VkDeviceSize align = std::max<VkDeviceSize>(treq.alignment, 4096u);
                    const VkDeviceSize aligned = (*tileOffset + align - 1) & ~(align - 1);
                    if (aligned + treq.size <= tileMemBytes &&
                        vkBindImageMemory(dev, img.image, tileMem, aligned) == VK_SUCCESS) {
                        *tileOffset = aligned + treq.size;
                        img.inTileHeap = true;
                        return true;
                    }
                }
                vkDestroyImage(dev, img.image, nullptr);
                img.image = VK_NULL_HANDLE;
                return false;
            }
            uint32_t mt = findMemType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (mt == UINT32_MAX) throw std::runtime_error("[vk-apex] No device_local memory type for image");
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = mr.size;
            mai.memoryTypeIndex = mt;
            vk_check(vkAllocateMemory(dev, &mai, nullptr, &img.mem), "vkAllocateMemory(image)");
            vk_check(vkBindImageMemory(dev, img.image, img.mem, 0), "vkBindImageMemory");
            return true;
        };

        if (!(tryTile && buildImg(true))) {
            if (!buildImg(false)) throw std::runtime_error("[vk-apex] vkCreateImage failed");
        }

        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = img.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(vkCreateImageView(dev, &ivci, nullptr, &img.view), "vkCreateImageView");
        return img;
    }

    void destroyImage(ImageObj& img) {
        if (!dev) return;
        if (img.view) { vkDestroyImageView(dev, img.view, nullptr); img.view = VK_NULL_HANDLE; }
        if (img.image) { vkDestroyImage(dev, img.image, nullptr); img.image = VK_NULL_HANDLE; }
        if (img.mem) { vkFreeMemory(dev, img.mem, nullptr); img.mem = VK_NULL_HANDLE; }
        img.inTileHeap = false;
        img.initialized = false;
    }

    VkShaderModule makeShader(const uint32_t* words, size_t byteSize) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = byteSize;
        smci.pCode = words;
        VkShaderModule m = VK_NULL_HANDLE;
        vk_check(vkCreateShaderModule(dev, &smci, nullptr, &m), "vkCreateShaderModule");
        return m;
    }

    void importSharedSource(Slot& s, uint32_t w, uint32_t h) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = cfg.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        hr_check(d3d12Dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd,
                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s.d3d12Src)), "CreateCommittedResource(shared)");
        NtHandle handle;
        hr_check(d3d12Dev->CreateSharedHandle(s.d3d12Src.Get(), nullptr, GENERIC_ALL, nullptr, &handle.value),
                 "CreateSharedHandle(src)");
        hr_check(d3d11Dev5->OpenSharedResource1(handle.value, IID_PPV_ARGS(&s.d3d11Src)), "OpenSharedResource1(src)");

        // Adreno Vulkan 1.4 ICD quirk: external D3D12 B8G8R8A8_UNORM imported as VK_FORMAT_B8G8R8A8_UNORM
        // samples as zero in shaders, whereas importing the same handle as VK_FORMAT_R8G8B8A8_UNORM
        // (matching Adreno's internal tiled RGBA channel layout) reads bit-exact pixels with zero copy!
        const VkFormat importFmt = cfg.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        VkExternalMemoryImageCreateInfo emici{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emici.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emici};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = importFmt;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ici.sharingMode = (hasDedicatedCompute && !cfg.single_submit) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        uint32_t fams[2] = {gfxFamily, computeFamily};
        if (ici.sharingMode == VK_SHARING_MODE_CONCURRENT) {
            ici.queueFamilyIndexCount = 2;
            ici.pQueueFamilyIndices = fams;
        }
        vk_check(vkCreateImage(dev, &ici, nullptr, &s.srcImg.image), "vkCreateImage(external)");

        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, s.srcImg.image, &mr);
        VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        vk_check(vkGetMemoryWin32HandlePropertiesKHR(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT,
                 handle.value, &hprops), "vkGetMemoryWin32HandlePropertiesKHR");
        uint32_t mt = findMemType(mr.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) mt = findMemType(mr.memoryTypeBits & hprops.memoryTypeBits, 0);
        if (mt == UINT32_MAX) throw std::runtime_error("[vk-apex] No external memory type for WGC source");

        VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dai.image = s.srcImg.image;
        VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
        imi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
        imi.handle = handle.value;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        vk_check(vkAllocateMemory(dev, &mai, nullptr, &s.srcImg.mem), "vkAllocateMemory(external)");
        vk_check(vkBindImageMemory(dev, s.srcImg.image, s.srcImg.mem, 0), "vkBindImageMemory(external)");
        s.srcImg.external = true;

        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = s.srcImg.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = importFmt;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_check(vkCreateImageView(dev, &ivci, nullptr, &s.srcImg.view), "vkCreateImageView(external)");
        s.activeSrcImage = s.srcImg.image;
        s.activeSrcView = s.srcImg.view;
        s.originX = 0;
        s.originY = 0;
        s.usingDirectWgc = false;
    }

    bool importWgcImage(WgcImport& dst, HANDLE ntHandle, uint32_t w, uint32_t h) {
        constexpr VkExternalMemoryHandleTypeFlagBits kWgcKind = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
        const VkFormat importFmt = cfg.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;

        VkMemoryWin32HandlePropertiesKHR hprops{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        if (vkGetMemoryWin32HandlePropertiesKHR(dev, kWgcKind, ntHandle, &hprops) != VK_SUCCESS || !hprops.memoryTypeBits) {
            return false;
        }

        VkExternalMemoryImageCreateInfo emici{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emici.handleTypes = kWgcKind;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emici};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = importFmt;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ici.sharingMode = (hasDedicatedCompute && !cfg.single_submit) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        uint32_t fams[2] = {gfxFamily, computeFamily};
        if (ici.sharingMode == VK_SHARING_MODE_CONCURRENT) {
            ici.queueFamilyIndexCount = 2;
            ici.pQueueFamilyIndices = fams;
        }
        ImageObj img{};
        if (vkCreateImage(dev, &ici, nullptr, &img.image) != VK_SUCCESS) return false;

        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, img.image, &mr);
        uint32_t mt = findMemType(mr.memoryTypeBits & hprops.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) mt = findMemType(mr.memoryTypeBits & hprops.memoryTypeBits, 0);
        if (mt == UINT32_MAX) {
            destroyImage(img);
            return false;
        }

        VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dai.image = img.image;
        VkImportMemoryWin32HandleInfoKHR imi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &dai};
        imi.handleType = kWgcKind;
        imi.handle = ntHandle;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imi};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        if (vkAllocateMemory(dev, &mai, nullptr, &img.mem) != VK_SUCCESS ||
            vkBindImageMemory(dev, img.image, img.mem, 0) != VK_SUCCESS) {
            destroyImage(img);
            return false;
        }
        img.external = true;

        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = img.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = importFmt;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(dev, &ivci, nullptr, &img.view) != VK_SUCCESS) {
            destroyImage(img);
            return false;
        }
        dst.img = img;
        dst.w = w;
        dst.h = h;
        return true;
    }

    // r35 Step 8: Release ANY finished WGC lease in wgcLeases (not just front()), so a single
    // stuck DX12 job at the front of the queue never blocks completed leases behind it!
    void retireLeases(bool all, int forceSlot = -1, size_t maxKeep = SIZE_MAX, bool allowWait = true) {
        const size_t limit = (maxKeep == SIZE_MAX) ? size_t(wgcCredits) : maxKeep;
        auto checkReady = [&](const WgcLease& lease, bool& drawDone, bool& vkProxyDone, bool& dx12Done) {
            VkFence f = (lease.slot >= 0 && lease.slot < 3) ? slots[lease.slot].drawFence : VK_NULL_HANDLE;
            const bool needFillFence = (fillFence != VK_NULL_HANDLE && lease.slot >= 0 && lease.slot == fillSlot);
            drawDone = all || (lease.drawSubmitted && (!f || vkGetFenceStatus(dev, f) == VK_SUCCESS) &&
                               (!needFillFence || vkGetFenceStatus(dev, fillFence) == VK_SUCCESS));
            vkProxyDone = all || (lease.proxyTicket == 0);
            if (!vkProxyDone) {
                uint64_t val = 0;
                vkProxyDone = (vkGetSemaphoreCounterValue(dev, proxyDoneSem, &val) == VK_SUCCESS && val >= lease.proxyTicket);
            }
            dx12Done = all || (lease.dx12Ticket == 0) || !inputProducer || dx12DisabledFatal.load(std::memory_order_acquire);
            if (!dx12Done) {
                dx12Done = inputProducer->is_ticket_done(lease.dx12Ticket);
            }
        };

        // Pass 1: Non-blocking sweep over ALL leases — immediately retire every completed lease!
        for (auto it = wgcLeases.begin(); it != wgcLeases.end(); ) {
            if (!all && !it->drawSubmitted && forceSlot != it->slot) {
                ++it;
                continue;
            }
            bool drawDone = false, vkProxyDone = false, dx12Done = false;
            checkReady(*it, drawDone, vkProxyDone, dx12Done);
            if (drawDone && vkProxyDone && dx12Done) {
                auto fn = std::move(it->close);
                it = wgcLeases.erase(it);
                if (fn) fn();
                if (direct) ++direct->released;
            } else {
                ++it;
            }
        }

        if (!allowWait || wgcLeases.empty()) return;

        // Pass 2: Blocking retirement only when draining all, matching forceSlot, or above credit limit.
        // Never release a lease whose DX12 job timed out; skip past it so other eligible leases can still retire!
        for (auto it = wgcLeases.begin(); it != wgcLeases.end(); ) {
            if (!all && !it->drawSubmitted && forceSlot != it->slot) {
                ++it;
                continue;
            }
            const bool needThis = all || (wgcLeases.size() > limit) || (forceSlot >= 0 && it->slot == forceSlot);
            if (!needThis) {
                ++it;
                continue;
            }
            bool drawDone = false, vkProxyDone = false, dx12Done = false;
            checkReady(*it, drawDone, vkProxyDone, dx12Done);
            if (!drawDone || !vkProxyDone || !dx12Done) {
                VkFence f = (it->slot >= 0 && it->slot < 3) ? slots[it->slot].drawFence : VK_NULL_HANDLE;
                const bool needFillFence = (fillFence != VK_NULL_HANDLE && it->slot >= 0 && it->slot == fillSlot);
                const double t0 = nowMs();
                if (!drawDone && it->drawSubmitted && f) {
                    VkResult lastRes = VK_SUCCESS;
                    hexen::resilience::VkFenceStallConfig stallCfg{};
                    stallCfg.step_timeout_ns = stallStepNs > 0 ? stallStepNs : 100000000ull;
                    stallCfg.hide_after_ms = stallHideMs > 0.0 ? stallHideMs : 250.0;
                    stallCfg.fault_after_ms = stallFaultMs > 0.0 ? stallFaultMs : 2000.0;
                    double stalledMs = 0.0;
                    const auto wo = hexen::resilience::wait_fence_with_stall_policy(
                        [&](uint64_t stepNs) -> int {
                            lastRes = vkWaitForFences(dev, 1, &f, VK_TRUE, stepNs);
                            if (lastRes == VK_SUCCESS) return 0;
                            if (lastRes == VK_TIMEOUT) return 1;
                            return -1;
                        },
                        [this]() { return nowMs(); },
                        [&](bool hide) { if (stallCallback) stallCallback(hide); },
                        [&]() { return stopRequested ? stopRequested() : false; },
                        stallCfg, &stalledMs);
                    if (wo == hexen::resilience::VkFenceWaitOutcome::StalledTimeout) {
                        if (direct) ++direct->timedOut;
                        throw std::runtime_error("WGC lease draw wait stalled > 2000ms (VK_TIMEOUT)");
                    }
                    if (wo == hexen::resilience::VkFenceWaitOutcome::DeviceError) {
                        vk_check(lastRes, "WGC lease draw wait");
                    }
                    if (wo == hexen::resilience::VkFenceWaitOutcome::Aborted) break;
                    drawDone = true;
                }
                if (needFillFence && vkGetFenceStatus(dev, fillFence) != VK_SUCCESS) {
                    vk_check(vkWaitForFences(dev, 1, &fillFence, VK_TRUE, 2000000000ull), "WGC lease fill wait");
                    harvestFillTimestamps();
                    fillSlot = -1;
                }
                if (!vkProxyDone && it->proxyTicket > 0) {
                    uint64_t pt = it->proxyTicket;
                    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &proxyDoneSem, &pt};
                    vk_check(vkWaitSemaphores(dev, &wi, 2000000000ull), "WGC lease proxy wait");
                    vkProxyDone = true;
                }
                if (!dx12Done && it->dx12Ticket > 0 && inputProducer && !dx12DisabledFatal.load(std::memory_order_acquire)) {
                    hexen::vk_input::ProducedSlot ps{};
                    try {
                        dx12Done = inputProducer->wait(it->slot, it->dx12Ticket,
                                                       std::max<uint64_t>(250ull, cfg.dx12_stuck_timeout_ms), ps,
                                                       /*count_timeout=*/true, /*after_present_wait=*/true);
                        if (!dx12Done) {
                            tripDx12Cooldown(false, it->dx12Ticket);
                        }
                    } catch (const hexen::vk_input::DeviceRemovedError&) {
                        tripDx12Cooldown(true, it->dx12Ticket);
                        dx12Done = true;
                    } catch (...) {
                        tripDx12Cooldown(false, it->dx12Ticket);
                    }
                }
                if (direct) {
                    direct->waitMs += nowMs() - t0;
                    ++direct->waits;
                }
                if (!all && (!drawDone || !vkProxyDone || !dx12Done)) {
                    ++it;
                    continue;
                }
            }
            auto fn = std::move(it->close);
            it = wgcLeases.erase(it);
            if (fn) fn();
            if (direct) ++direct->released;
        }
    }

    bool tryBindWgc(ID3D11Texture2D* tex, Slot& s, int cx, int cy) {
        if (!direct || directWgcUnsupported || directWgcSmallPool || !tex) return false;
        // Reclaim any finished leases non-blockingly first. If all direct-WGC credits are still
        // busy on WDDM Node 0 behind a heavy 3D game, skip direct bind for this single frame
        // (clean ~0.1 ms GPU copy fallback) instead of stalling ~40+ ms synchronously in hold().
        retireLeases(false, -1, SIZE_MAX, false);
        if (wgcLeases.size() >= size_t(wgcCredits)) {
            ++direct->switches;
            return false;
        }
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        const DXGI_FORMAT wantFmt = cfg.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
        if (cx < 0 || cy < 0 || uint64_t(cx) + width > d.Width || uint64_t(cy) + height > d.Height ||
            d.ArraySize != 1 || d.MipLevels != 1 || d.SampleDesc.Count != 1 || d.Format != wantFmt ||
            !(d.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) ||
            (d.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) {
            return false;
        }
        static constexpr GUID kWgcKey{0xd08214db, 0x976e, 0x4faf, {0xb9, 0x84, 0x20, 0x72, 0x2f, 0xfe, 0x06, 0xc9}};
        ComPtr<WgcExport> token;
        UINT sz = sizeof(WgcExport*);
        const HRESULT ghr = tex->GetPrivateData(kWgcKey, &sz, token.GetAddressOf());
        if (ghr == DXGI_ERROR_NOT_FOUND) {
            ComPtr<IDXGIResource1> dxr;
            if (FAILED(tex->QueryInterface(IID_PPV_ARGS(&dxr)))) return false;
            token.Attach(new WgcExport);
            if (FAILED(dxr->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &token->handle.value)) ||
                !token->handle.value) {
                return false;
            }
            if (FAILED(tex->SetPrivateDataInterface(kWgcKey, token.Get()))) return false;
        } else if (FAILED(ghr) || !token || !token->handle.value) {
            return false;
        }

        WgcImport* found = nullptr;
        for (auto& wi : wgcImports) {
            if (wi.token.Get() == token.Get() && wi.w == d.Width && wi.h == d.Height && wi.img.image) {
                found = &wi;
                break;
            }
        }
        if (!found) {
            for (auto& wi : wgcImports) {
                if (!wi.token) { found = &wi; break; }
            }
            if (!found) {
                // WGC recreated its capture pool: drain before releasing old pool imports.
                drain();
                for (auto& wi : wgcImports) {
                    destroyImage(wi.img);
                    wi.token.Reset();
                    wi.d3d12.Reset();
                    wi.w = wi.h = 0;
                }
                found = &wgcImports[0];
            }
            if (!importWgcImage(*found, token->handle.value, d.Width, d.Height)) {
                directWgcUnsupported = true;
                return false;
            }
            found->token = token;
            found->d3d12.Reset();
            if (direct) ++direct->imports;
        }

        if (inputProducer && !found->d3d12) {
            if (FAILED(d3d12Dev->OpenSharedHandle(token->handle.value, IID_PPV_ARGS(&found->d3d12)))) {
                // Fall back to copy into s.d3d12Src when DX12 cannot open direct WGC handle directly.
                return false;
            }
        }

        // Guard against reusing an image still referenced by an unretired GPU lease:
        // avoid a synchronous stall by falling back to copy for this frame.
        for (const auto& lease : wgcLeases) {
            if (lease.image == found->img.image) {
                ++direct->switches;
                return false;
            }
        }
        s.activeSrcImage = found->img.image;
        s.activeSrcView = found->img.view;
        s.activeD3d12Src = found->d3d12.Get();
        s.originX = cx;
        s.originY = cy;
        s.usingDirectWgc = true;
        return true;
    }

    void uploadCompactHost(ImageObj& dst, const void* srcData) {
        if (!dst.initialized) {
            VkHostImageLayoutTransitionInfo trans{VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO};
            trans.image = dst.image;
            trans.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            trans.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            trans.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk_check(pTransitionImageLayout(dev, 1, &trans), "vkTransitionImageLayout(compact)");
            dst.initialized = true;
        }
        VkMemoryToImageCopy region{VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY};
        region.pHostPointer = srcData;
        region.memoryRowLength = 0;
        region.memoryImageHeight = 0;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {compactW, compactH, 1};
        VkCopyMemoryToImageInfo info{VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO};
        info.dstImage = dst.image;
        info.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info.regionCount = 1;
        info.pRegions = &region;
        vk_check(pCopyMemoryToImage(dev, &info), "vkCopyMemoryToImage(compact)");
    }

    void uploadGridHost(ImageObj& dst, const void* srcData) {
        if (!dst.initialized) {
            VkHostImageLayoutTransitionInfo trans{VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO};
            trans.image = dst.image;
            trans.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            trans.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            trans.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk_check(pTransitionImageLayout(dev, 1, &trans), "vkTransitionImageLayout(grid)");
            dst.initialized = true;
        }
        VkMemoryToImageCopy region{VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY};
        region.pHostPointer = srcData;
        region.memoryRowLength = 0;
        region.memoryImageHeight = 0;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {grid2W, grid2H, 1};
        VkCopyMemoryToImageInfo info{VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO};
        info.dstImage = dst.image;
        info.dstImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info.regionCount = 1;
        info.pRegions = &region;
        vk_check(pCopyMemoryToImage(dev, &info), "vkCopyMemoryToImage(grid)");
    }

    static VkTimeDomainKHR vkHostTimeDomain(hexen::vk_clock::HostDomain dom) {
        switch (dom) {
            case hexen::vk_clock::HostDomain::QueryPerformanceCounter:
                return VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
            case hexen::vk_clock::HostDomain::ClockMonotonicRaw:
                return VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR;
            default:
                return VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
        }
    }

    bool refreshDrawClock(bool force = false) {
        if (!caps.calibrated_timestamps || !pGetCalibratedTimestamps || !dev) return false;
        const double now = nowMs();
        if (!force && !drawClockForceRefresh && !drawClock.needs_refresh(now)) return drawClock.valid();
        const VkTimeDomainKHR hostDom = vkHostTimeDomain(hexen::vk_clock::default_host_domain());
        VkCalibratedTimestampInfoKHR cinfo[2] = {
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, hostDom},
        };
        uint64_t ts[2]{}, maxDevNs = 0;
        if (pGetCalibratedTimestamps(dev, 2, cinfo, ts, &maxDevNs) == VK_SUCCESS) {
            if (drawClock.update(ts[0], ts[1], maxDevNs, now)) {
                caps.calibrated_max_dev_us = double(maxDevNs) / 1000.0;
                drawClockForceRefresh = false;
                return true;
            }
        }
        return drawClock.valid();
    }

    void harvestCompletedSlotsNonBlocking() {
        if (!dev || !queryPool) return;
        for (int i = 0; i < 3; ++i) {
            auto& s = slots[i];
            if ((s.hasTimestamps || s.hasProxyTs || s.hasStepTs) && s.drawFence &&
                vkGetFenceStatus(dev, s.drawFence) == VK_SUCCESS) {
                harvestTimestamps(i);
            }
        }
    }

    void harvestTimestamps(int slotIdx) {
        if (!queryPool || tickMs <= 0.0) return;
        auto& s = slots[slotIdx];
        if (!s.hasTimestamps && !s.hasProxyTs && !s.hasStepTs) return;
        auto span = [&](uint64_t a, uint64_t b) -> double {
            return double((b - a) & tsMask) * tickMs;
        };
        const uint32_t qBase = uint32_t(slotIdx) * kSlotQueries;
        double proxyMs = 0.0, flowMs = 0.0, reconMs = 0.0, drawMs = 0.0;
        double preAcqWaitMs = -1.0, reconAfterAcqMs = -1.0;
        bool gotDraw = false;
        if (s.hasProxyTs) {
            uint64_t pts[2]{};
            if (vkGetQueryPoolResults(dev, queryPool, qBase, 2, sizeof(pts), pts, sizeof(uint64_t),
                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                proxyMs = span(pts[0], pts[1]);
                if (proxyMs > 0.0 && proxyMs < 200.0) {
                    lastProxyGpuMs.store(proxyMs, std::memory_order_relaxed);
                }
                if (drawClock.valid() && s.proxySubmitHostTick != 0ull) {
                    const auto pt = drawClock.compute_submit_timing(s.proxySubmitHostTick, pts[0], pts[1]);
                    if (pt.valid) {
                        lastProxyServiceMs.store(pt.service_ms, std::memory_order_relaxed);
                    }
                }
            }
            if (s.hasIonLiftTs) {
                uint64_t its[2]{};
                if (vkGetQueryPoolResults(dev, queryPool, qBase + 8u, 2, sizeof(its), its, sizeof(uint64_t),
                                          VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    lastIonLiftMs.store(span(its[0], its[1]), std::memory_order_relaxed);
                }
            }
        }
        if (s.hasTimestamps) {
            uint64_t dts[6]{};
            if (vkGetQueryPoolResults(dev, queryPool, qBase + 2u, 6, sizeof(dts), dts, sizeof(uint64_t),
                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                flowMs = s.hasFlowTs ? span(dts[0], dts[1]) : 0.0;
                reconMs = span(dts[2], dts[3]);
                drawMs = span(dts[4], dts[5]);
                // r42 Step 1c: Separate swapchain acquireSem wait (pre-scPre -> post-scPre)
                // from true recon renderpass execution (post-scPre -> post-EndRendering).
                uint64_t acqTs[2]{};
                if (vkGetQueryPoolResults(dev, queryPool, qBase + 12u, 2, sizeof(acqTs), acqTs,
                                          sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    // acqTs[0] = qBase+12 (post-scPre COLOR_ATTACHMENT_OUTPUT)
                    // acqTs[1] = qBase+13 (pre-scPre COMPUTE_SHADER)
                    const double aw = span(acqTs[1], acqTs[0]);
                    const double ra = span(acqTs[0], dts[3]);
                    if (aw >= 0.0 && aw < 250.0) preAcqWaitMs = aw;
                    if (ra >= 0.0 && ra < 250.0) reconAfterAcqMs = ra;
                }
                if (drawMs >= 0.0 && drawMs < 200.0) {
                    lastRealGpuMs.store(drawMs, std::memory_order_relaxed);
                    drawLateDepth1.observe_draw_gpu_ms(drawMs);
                    gotDraw = true;
                }
                if (drawClock.valid() && s.drawSubmitHostTick != 0ull) {
                    const auto timing = drawClock.compute_submit_timing(s.drawSubmitHostTick, dts[4], dts[5]);
                    if (timing.valid) {
                        lastDrawQueueWaitMs.store(timing.queue_wait_ms, std::memory_order_relaxed);
                        lastDrawTotalSlackMs.store(timing.queue_wait_ms + s.drawLaWaitMs, std::memory_order_relaxed);
                        lastDrawServiceMs.store(timing.service_ms, std::memory_order_relaxed);
                        {
                            std::lock_guard<std::mutex> lk(drawSlackMu);
                            if (retiredDrawSlackSamples.size() < 64u) {
                                retiredDrawSlackSamples.push_back({timing.queue_wait_ms, s.drawLaWaitMs, timing.gpu_exec_ms});
                            }
                        }
                        recentRetiredS2g[3] = recentRetiredS2g[2];
                        recentRetiredS2g[2] = recentRetiredS2g[1];
                        recentRetiredS2g[1] = recentRetiredS2g[0];
                        recentRetiredS2g[0] = timing.queue_wait_ms;
                        if (s.drawPresentQpc > 0 && s.drawSubmitWallMs > 0.0 && frameStageSplit.size() < 16384u) {
                            const double capWall = (s.drawCaptureWallMs > 0.0) ? s.drawCaptureWallMs : s.captureWallMs;
                            if (capWall > 0.0) {
                                const double capToSub = std::max(0.0, s.drawSubmitWallMs - capWall);
                                const double subToPres = double(s.drawPresentQpc) * qpcMs - s.drawSubmitWallMs;
                                if (capToSub < 500.0 && subToPres >= -5.0 && subToPres < 500.0) {
                                    double subToHost = -1.0;
                                    double endToHost = -1.0;
                                    if (s.drawWatchTicket > 0) {
                                        std::lock_guard<std::mutex> hlk(drawHostCompleteMu);
                                        auto it = drawHostCompleteMap.find(s.drawWatchTicket);
                                        if (it != drawHostCompleteMap.end()) {
                                            subToHost = it->second;
                                            endToHost = subToHost - (timing.queue_wait_ms + timing.gpu_exec_ms);
                                        }
                                    }
                                    FrameStageSplitSample sp{};
                                    sp.present_qpc = s.drawPresentQpc;
                                    sp.cap_to_submit_ms = capToSub;
                                    sp.submit_to_gpu_start_ms = timing.queue_wait_ms;
                                    sp.gpu_start_to_end_ms = timing.gpu_exec_ms;
                                    sp.submit_to_present_ms = subToPres;
                                    sp.submit_to_host_complete_ms = subToHost;
                                    sp.acquire_wait_gpu_ms = preAcqWaitMs;
                                    sp.recon_after_acq_ms = reconAfterAcqMs;
                                    sp.draw_end_to_host_complete_ms = endToHost;
                                    sp.has_source_to_pickup = s.drawHasSourceToPickup;
                                    sp.source_to_pickup_ms = s.drawSourceToPickupMs;
                                    frameStageSplit.push_back(sp);
                                    frameStageTickets.push_back(s.drawWatchTicket);
                                }
                            }
                        }
                        if (lateApexShadow && lateApexShadow->enabled() && s.drawSubmitWallMs > 0.0) {
                            hexen::late_apex::DrawCompleteEvent ev{};
                            ev.meta = s.drawMeta;
                            if (ev.meta.source_capture_ms <= 0.0) {
                                ev.meta.source_capture_ms = (s.drawCaptureWallMs > 0.0) ? s.drawCaptureWallMs : s.captureWallMs;
                            }
                            ev.cpu_submit_ms = s.drawSubmitWallMs;
                            ev.gpu_start_ms = s.drawSubmitWallMs + timing.queue_wait_ms;
                            ev.gpu_end_ms = ev.gpu_start_ms + timing.gpu_exec_ms;
                            ev.flow_gpu_ms = flowMs;
                            ev.recon_gpu_ms = reconMs;
                            ev.present_qpc_ms = (s.drawPresentQpc > 0) ? (double(s.drawPresentQpc) * qpcMs) : 0.0;
                            ev.gpu_ts_valid = true;
                            lateApexShadow->record_draw_complete(ev);
                        }
                    } else {
                        drawClockForceRefresh = true;
                    }
                }
            }
        }
        if (gotDraw && direct) {
            direct->dxTiming.push_back({proxyMs, flowMs, reconMs, drawMs, s.uploadCpuMs, s.submitCpuMs});
        }
        if (s.hasStepTs && direct && direct->flowStepGpuMs.size() < 20000) {
            uint64_t stepTs[2]{};
            if (vkGetQueryPoolResults(dev, queryPool, qBase + 10u, 2, sizeof(stepTs), stepTs,
                                      sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                direct->flowStepGpuMs.push_back(span(stepTs[0], stepTs[1]));
            }
        }
        s.hasTimestamps = false;
        s.hasProxyTs = false;
        s.hasStepTs = false;
        s.proxySubmitHostTick = 0ull;
        s.drawSubmitHostTick = 0ull;
        s.drawSubmitWallMs = 0.0;
        s.drawCaptureWallMs = 0.0;
        s.drawHasSourceToPickup = false;
        s.drawSourceToPickupMs = 0.0;
        s.drawLaWaitMs = 0.0;
        s.drawPresentQpc = 0;
        s.drawWatchTicket = 0;
        s.drawMeta = {};
    }

    void harvestFillTimestamps() {
        if (!queryPool || tickMs <= 0.0 || !hasFillTs) return;
        uint64_t ts[2]{};
        if (vkGetQueryPoolResults(dev, queryPool, kFillQBase, 2u, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const double ms = double((ts[1] - ts[0]) & tsMask) * tickMs;
            if (ms > 0.0 && ms < 200.0) lastFillGpuMs.store(ms, std::memory_order_relaxed);
        }
        hasFillTs = false;
    }

    void recordProxyInto(VkCommandBuffer cmd, int slotIdx, Slot& s, const Frame& f, uint32_t queueFamily) {
        // Acquire externally written WGC source in GENERAL layout (NEVER UNDEFINED, which clears UBWC on BGRA8!)
        VkExternalMemoryAcquireUnmodifiedEXT unmod{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXT};
        unmod.acquireUnmodifiedMemory = VK_TRUE;

        VkImageMemoryBarrier2 barriers[2]{};
        uint32_t bc = 0;
        barriers[bc] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        if (caps.acquire_unmodified) barriers[bc].pNext = &unmod;
        barriers[bc].srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        barriers[bc].srcAccessMask = VK_ACCESS_2_NONE;
        barriers[bc].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        barriers[bc].dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        barriers[bc].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barriers[bc].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barriers[bc].srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        barriers[bc].dstQueueFamilyIndex = queueFamily;
        barriers[bc].image = s.activeSrcImage ? s.activeSrcImage : s.srcImg.image;
        barriers[bc].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        s.srcImg.initialized = true;
        ++bc;

        barriers[bc] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barriers[bc].srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        barriers[bc].srcAccessMask = VK_ACCESS_2_NONE;
        barriers[bc].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        barriers[bc].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        barriers[bc].oldLayout = (s.compactImg.initialized && !s.compactImg.inTileHeap)
            ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
        barriers[bc].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barriers[bc].image = s.compactImg.image;
        barriers[bc].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        s.compactImg.initialized = true;
        ++bc;

        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = bc;
        dep.pImageMemoryBarriers = barriers;
        vkCmdPipelineBarrier2(cmd, &dep);

        // Push descriptors (zero descriptor pool / zero vkUpdateDescriptorSets!)
        VkDescriptorImageInfo srcInfo{boxSampler, s.activeSrcView ? s.activeSrcView : s.srcImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo srcLinInfo{linSampler, s.activeSrcView ? s.activeSrcView : s.srcImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo cmpInfo{VK_NULL_HANDLE, s.compactImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo umaInfo{s.umaProxy.buf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo fovInfo{foveaUbo.buf, 0, sizeof(foveated::GpuWarp)};

        VkWriteDescriptorSet writes[5]{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1,
                     (caps.qcom_box_filter && cfg.use_qcom_box)
                         ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                     &srcInfo, nullptr, nullptr};
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpInfo, nullptr, nullptr};
        writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1,
                     VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &umaInfo, nullptr};
        writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1,
                     VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &fovInfo, nullptr};
        writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1,
                     VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &srcLinInfo, nullptr, nullptr};

        const uint32_t qBase = uint32_t(slotIdx) * kSlotQueries;
        Frame pf = f;
        pf.pad[0] = cfg.foveate_area ? 1 : 0;
        const uint32_t rawMaxW = caps.qcom_max_box_w ? caps.qcom_max_box_w : 64u;
        const uint32_t rawMaxH = caps.qcom_max_box_h ? caps.qcom_max_box_h : 64u;
        const uint32_t effMaxW = std::clamp<uint32_t>(
            cfg.override_max_box_size ? std::min(rawMaxW, cfg.override_max_box_size) : rawMaxW, 2u, 65535u);
        const uint32_t effMaxH = std::clamp<uint32_t>(
            cfg.override_max_box_size ? std::min(rawMaxH, cfg.override_max_box_size) : rawMaxH, 2u, 65535u);
        pf.pad[1] = int((effMaxW & 0xFFFFu) | ((effMaxH & 0xFFFFu) << 16));
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, proxyPipe);
        vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, proxyPipeLayout, 0, 5, writes);
        vkCmdPushConstants(cmd, proxyPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Frame), &pf);
        if (queryPool) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 0u);
        }
        vkCmdDispatch(cmd, (compactW + 7) / 8, (compactH + 7) / 8, 1);
        if (queryPool) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 1u);
            s.hasProxyTs = true;
        }

        // Optional Zero-Copy GPU -> Hexagon V81 ION Lift chained directly while compactImg is hot in GMEM/L2!
        s.hasIonLiftTs = (ionLiftReady && ionLiftPipe != VK_NULL_HANDLE && s.ionSlot >= 0 && s.ionSlot < ionSlotCount);
        if (s.hasIonLiftTs) {
            VkMemoryBarrier2 mid{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mid.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            mid.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            mid.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            mid.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
            VkDependencyInfo mdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            mdep.memoryBarrierCount = 1; mdep.pMemoryBarriers = &mid;
            vkCmdPipelineBarrier2(cmd, &mdep);

            VkDescriptorImageInfo lCmp{VK_NULL_HANDLE, s.compactImg.view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo lNoise{ionNoiseBuf.buf, 0, VK_WHOLE_SIZE};
            VkDescriptorBufferInfo lWeights{ionWeightsBuf.buf, 0, VK_WHOLE_SIZE};
            VkDescriptorBufferInfo lIon{ionOutBufs[size_t(s.ionSlot)].buf, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet lw[4]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &lCmp, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lNoise, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lWeights, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lIon, nullptr},
            };
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ionLiftPipe);
            vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ionLiftPipeLayout, 0, 4, lw);
            vkCmdPushConstants(cmd, ionLiftPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(LiftPC), &s.ionPC);
            if (queryPool) {
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 8u);
            }
            vkCmdDispatch(cmd, uint32_t((s.ionPC.fieldW + 7) / 8), uint32_t((s.ionPC.fieldH + 7) / 8), 1);
            if (queryPool) {
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 9u);
            }
        } else if (queryPool) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 8u);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 9u);
        }

        // Host visibility barrier for UMA readback buffer + GPU visibility for flow/reconstruct
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo depOut{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        depOut.memoryBarrierCount = 1;
        depOut.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &depOut);
    }

    void recordDrawInto(VkCommandBuffer cmd, int slotIdx, Slot& s, SwapImage& target, Frame& f, bool includeProxy, bool hostGridsUpdated) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk_check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer(draw)");

        const uint32_t qBase = uint32_t(slotIdx) * kSlotQueries;
        if (queryPool) {
            if (includeProxy) vkCmdResetQueryPool(cmd, queryPool, qBase, 10);
            else vkCmdResetQueryPool(cmd, queryPool, qBase + 2u, 6);
            vkCmdResetQueryPool(cmd, queryPool, qBase + 12u, 2);
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, queryPool, qBase + 6u);
        }

        // Bind on-chip 15.625 MiB Adreno GMEM tile memory for this submit!
        if (tileMem != VK_NULL_HANDLE && pCmdBindTileMemoryQCOM && (flowInTileMem || (includeProxy && compactInTileMem))) {
            VkTileMemoryBindInfoQCOM tbi{VK_STRUCTURE_TYPE_TILE_MEMORY_BIND_INFO_QCOM, nullptr, tileMem};
            pCmdBindTileMemoryQCOM(cmd, &tbi);
        }

        if (includeProxy) {
            recordProxyInto(cmd, slotIdx, s, f, gfxFamily);
        } else if (s.compactNeedsCopyFromUma) {
            ImageObj& dstCompact = (s.drawUsesDx12Compact && s.compactHostImg.image) ? s.compactHostImg : s.compactImg;
            VkImageMemoryBarrier2 preCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            preCopy.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
            preCopy.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            preCopy.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            preCopy.oldLayout = dstCompact.initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
            preCopy.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            preCopy.image = dstCompact.image;
            preCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            preDep.imageMemoryBarrierCount = 1; preDep.pImageMemoryBarriers = &preCopy;
            vkCmdPipelineBarrier2(cmd, &preDep);
            dstCompact.initialized = true;

            VkBufferImageCopy creg{};
            creg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            creg.imageExtent = {compactW, compactH, 1};
            vkCmdCopyBufferToImage(cmd, s.umaProxy.buf, dstCompact.image, VK_IMAGE_LAYOUT_GENERAL, 1, &creg);

            VkMemoryBarrier2 postC{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            postC.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            postC.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            postC.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            postC.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            postDep.memoryBarrierCount = 1; postDep.pMemoryBarriers = &postC;
            vkCmdPipelineBarrier2(cmd, &postDep);
            s.compactNeedsCopyFromUma = false;
        }

        // Explicit host-to-shader cache visibility barrier after vkCopyMemoryToImage so Adreno L2/texture
        // cache never samples stale edit/guide/compact texels!
        if (hostGridsUpdated) {
            VkMemoryBarrier2 hbar{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            hbar.srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            hbar.srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT;
            hbar.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            hbar.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
            VkDependencyInfo hdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            hdep.memoryBarrierCount = 1; hdep.pMemoryBarriers = &hbar;
            vkCmdPipelineBarrier2(cmd, &hdep);
        }

        // If host_image_copy is not active, copy staged guide/edit into the acquired immutable corrRing slot.
        auto& activeCorr = corrRingImgs[std::clamp(s.activeCorrSlot, 0, 3)];
        if (!(caps.host_image_copy && cfg.use_host_image_copy) && pendingEdit && s.pendingStageUpload) {
            const bool copyGuide = (pendingGuide != nullptr);
            if (copyGuide) std::memcpy(s.gridStage.mapped, pendingGuide, gridBytes);
            std::memcpy(static_cast<uint8_t*>(s.gridStage.mapped) + gridBytes, pendingEdit, gridBytes);
            VkImageMemoryBarrier2 tb[2]{};
            uint32_t tbc = 0;
            auto pushInit = [&](ImageObj& gimg) {
                tb[tbc] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                tb[tbc].srcStageMask = VK_PIPELINE_STAGE_2_NONE;
                tb[tbc].dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                tb[tbc].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                tb[tbc].oldLayout = gimg.initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
                tb[tbc].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                tb[tbc].image = gimg.image;
                tb[tbc].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                gimg.initialized = true;
                ++tbc;
            };
            if (copyGuide) pushInit(activeCorr.guideImg);
            pushInit(activeCorr.editImg);
            VkDependencyInfo tdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            tdep.imageMemoryBarrierCount = tbc; tdep.pImageMemoryBarriers = tb;
            vkCmdPipelineBarrier2(cmd, &tdep);
            VkBufferImageCopy reg{};
            reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            reg.imageExtent = {grid2W, grid2H, 1};
            if (copyGuide) {
                vkCmdCopyBufferToImage(cmd, s.gridStage.buf, activeCorr.guideImg.image, VK_IMAGE_LAYOUT_GENERAL, 1, &reg);
            }
            reg.bufferOffset = gridBytes;
            vkCmdCopyBufferToImage(cmd, s.gridStage.buf, activeCorr.editImg.image, VK_IMAGE_LAYOUT_GENERAL, 1, &reg);
            VkMemoryBarrier2 postCopy{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            postCopy.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            postCopy.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            postCopy.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            postCopy.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            VkDependencyInfo pdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            pdep.memoryBarrierCount = 1; pdep.pMemoryBarriers = &postCopy;
            vkCmdPipelineBarrier2(cmd, &pdep);
            s.pendingStageUpload = false;
            s.uploadedVersion = pendingVersion;
        }
        // Ensure any bound sampled image that was skipped (e.g. resident-guide Sync or passthrough) is in GENERAL layout.
        {
            VkImageMemoryBarrier2 initBars[3]{};
            uint32_t ibc = 0;
            auto ensureGen = [&](ImageObj& im) {
                if (im.initialized || !im.image) return;
                initBars[ibc] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                initBars[ibc].srcStageMask = VK_PIPELINE_STAGE_2_NONE;
                initBars[ibc].dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                initBars[ibc].dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                initBars[ibc].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                initBars[ibc].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                initBars[ibc].image = im.image;
                initBars[ibc].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                im.initialized = true;
                ++ibc;
            };
            ensureGen(activeCorr.guideImg);
            ensureGen(activeCorr.editImg);
            if (!s.hasFlowTs) ensureGen(s.flowImg);
            if (ibc > 0) {
                VkDependencyInfo idep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                idep.imageMemoryBarrierCount = ibc;
                idep.pImageMemoryBarriers = initBars;
                vkCmdPipelineBarrier2(cmd, &idep);
            }
        }

        // r38 Step 3A: Inline GPU short-step right inside drawCmd (after proxy, before flowCatchupPipe).
        // Zero 2nd VkSubmitInfo2 batch, zero stepDoneSem wait, zero delay to proxyDoneSem for Hexagon V81!
        if (inlineFlowStepsActive()) {
            VkImageView stepCmpView = (s.drawUsesDx12Compact && s.compactHostImg.view)
                ? s.compactHostImg.view : s.compactImg.view;
            const uint32_t qStep = uint32_t(slotIdx) * kSlotQueries + 10u;
            if (queryPool && direct) vkCmdResetQueryPool(cmd, queryPool, qStep, 2);
            const auto rec = flowStepsEngine.record_from_image(
                cmd, stepCmpView, grid1H,
                (queryPool && direct) ? queryPool : VK_NULL_HANDLE, qStep);
            s.stepTicket = 0;
            s.stepInlineInDraw = true;
            s.stepRingSlot = rec.step_slot;
            s.stepTileCount = rec.tile_count;
            s.stepProduced = rec.produced_step;
            s.hasStepTs = (queryPool != VK_NULL_HANDLE && direct != nullptr && rec.produced_step);
            if (rec.produced_step) {
                pushRecentStep(rec.step_slot, 0);
                if (direct) ++direct->flowStepInlineDraws;
            }
        }

        // Residual motion refinement pass (16x16 or r40 Step 3 8x8 tiles) -> writes directly into GMEM flowImg!
        s.hasFlowTs = (f.action != 0 && (f.regional & 4) != 0);
        bool flowUsed8x8 = false;
        if (s.hasFlowTs) {
            VkImageMemoryBarrier2 fb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            fb.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
            fb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            fb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            fb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            fb.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            fb.image = s.flowImg.image;
            fb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            s.flowImg.initialized = true;
            VkDependencyInfo fdep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            fdep.imageMemoryBarrierCount = 1; fdep.pImageMemoryBarriers = &fb;
            vkCmdPipelineBarrier2(cmd, &fdep);

            VkImageView activeCmpView = (s.drawUsesDx12Compact && s.compactHostImg.view) ? s.compactHostImg.view : s.compactImg.view;
            VkDescriptorImageInfo cmpInfo{VK_NULL_HANDLE, activeCmpView, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo guiInfo{VK_NULL_HANDLE, activeCorr.guideImg.view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo flwInfo{VK_NULL_HANDLE, s.flowImg.view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo stInfo{flowStatsBuf.buf, 0, 16};
            const bool useGpuCatchup = flowCatchupRunning() && flowCatchupPipe != VK_NULL_HANDLE &&
                                       f.pad[1] > 0 && recentStepCount > 0;
            bool useCpuCatchup = !useGpuCatchup && cfg.enable_flow_catchup &&
                                 flowCatchupPipe != VK_NULL_HANDLE &&
                                 f.pad[1] > 0 && cpuStepCount > 0;
            int32_t cpuPad0 = 0;
            int cpuEffSteps = 0;
            if (useCpuCatchup) {
                const auto& m0 = cpuStepMeta[cpuStepRecent[0]];
                const double drawT = (curCpuDrawTimeMs > 0.0) ? curCpuDrawTimeMs : nowMs();
                const double stepDt = m0.to_ms - m0.from_ms;
                const bool hasTimes = (m0.to_ms > 0.0 && m0.from_ms > 0.0);
                const double stepAgeMs = hasTimes ? std::max(0.0, drawT - m0.to_ms) : 0.0;
                if (hasTimes) {
                    pushRingSample(catchupStepAgeSamples, catchupStepAgeWriteIdx, stepAgeMs);
                }
                if (hasTimes && (stepAgeMs > cfg.catchup_max_step_age_ms || stepDt <= 1.0)) {
                    ++catchupStepsTooOld;
                    useCpuCatchup = false;
                } else {
                    const int cRad = std::clamp(cfg.catchup_radius, 2, 6);
                    if (cfg.catchup_time_scale && hasTimes && curCpuAlignedTimeMs > 0.0) {
                        const double gapDt = std::max(0.0, drawT - curCpuAlignedTimeMs);
                        const float maxS = std::clamp(cfg.catchup_scale_max, 0.5f, 6.0f);
                        const float ratio = std::clamp(float(gapDt / stepDt), 0.0f, maxS);
                        if (ratio < 0.05f) {
                            useCpuCatchup = false;
                        } else {
                            const int q12 = std::clamp(int(std::lround(ratio * 4096.0f)), 1, 65535);
                            cpuPad0 = 0x100000 | ((cRad & 0xF) << 16) | q12;
                            cpuEffSteps = 1; // Single scaled step replaces 1-or-2 step count!
                        }
                    } else {
                        cpuPad0 = (cRad != 2) ? ((cRad & 0xF) << 16) : 0;
                        cpuEffSteps = std::min(f.pad[1], std::min(2, cpuStepCount));
                    }
                }
            }
            uint32_t activeFlowW = flowW;
            uint32_t activeFlowH = flowH;
            if (useGpuCatchup || useCpuCatchup) {
                Frame fc = f;
                if (useGpuCatchup) {
                    // r40 Step 2: only treat the chained GPU steps as a complete guided chain when
                    // the true needed step count fits in 1..4 AND we actually hold that many steps.
                    const bool chainComplete = (f.pad[1] >= 1 && f.pad[1] <= 4 && recentStepCount >= f.pad[1]);
                    const bool useGuided = cfg.flow_step_guided && chainComplete;
                    fc.pad[0] = useGuided ? 0x200000 : 0;
                    fc.pad[1] = std::min(f.pad[1], std::min(4, recentStepCount));
                    if (useGuided && cfg.vk_flow_8x8 && flowCatchup8x8Pipe != VK_NULL_HANDLE) {
                        flowUsed8x8 = true;
                        activeFlowW = flowImgW;
                        activeFlowH = flowImgH;
                    }
                } else {
                    fc.pad[0] = cpuPad0;
                    fc.pad[1] = cpuEffSteps;
                    const uint64_t nextDrawSeq = drawSubmitCounter + 1u;
                    cpuStepBoundDrawSeq[cpuStepRecent[0]] = nextDrawSeq;
                    if (cpuEffSteps >= 2 && cpuStepCount >= 2) {
                        cpuStepBoundDrawSeq[cpuStepRecent[1]] = nextDrawSeq;
                    }
                    ++catchupStepsGuessed;
                }
                auto gpuSlotBuf = [&](int idx) -> VkBuffer {
                    const uint32_t sl = (idx < recentStepCount) ? recentStepSlots[idx] : recentStepSlots[0];
                    return flowStepsEngine.tile_buffer(sl);
                };
                VkDescriptorBufferInfo sb0{
                    useGpuCatchup ? gpuSlotBuf(0) : cpuStepBufs[cpuStepRecent[0]].buf, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo sb1{
                    useGpuCatchup ? gpuSlotBuf(1)
                                  : cpuStepBufs[(cpuEffSteps >= 2 && cpuStepCount >= 2) ? cpuStepRecent[1] : cpuStepRecent[0]].buf,
                    0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo sb2{
                    useGpuCatchup ? gpuSlotBuf(2) : sb1.buffer, 0, VK_WHOLE_SIZE};
                VkDescriptorBufferInfo sb3{
                    useGpuCatchup ? gpuSlotBuf(3) : sb1.buffer, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet fw8[8]{
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpInfo, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiInfo, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flwInfo, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stInfo, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb0, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb1, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb2, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &sb3, nullptr},
                };
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flowUsed8x8 ? flowCatchup8x8Pipe : flowCatchupPipe);
                vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flowCatchupPipeLayout, 0, 8, fw8);
                vkCmdPushConstants(cmd, flowCatchupPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Frame), &fc);
            } else {
                VkWriteDescriptorSet fw[4]{
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &cmpInfo, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &guiInfo, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &flwInfo, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &stInfo, nullptr},
                };
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flowPipe);
                vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, flowPipeLayout, 0, 4, fw);
                vkCmdPushConstants(cmd, flowPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Frame), &f);
            }
            if (queryPool) vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 2u);
            vkCmdDispatch(cmd, (activeFlowW + 7u) / 8u, (activeFlowH + 7u) / 8u, 1);
            if (queryPool) vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 3u);

            VkMemoryBarrier2 flowDone{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            flowDone.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            flowDone.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            flowDone.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                (cfg.eval_flow_readback ? VK_PIPELINE_STAGE_2_COPY_BIT : 0ull);
            flowDone.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                (cfg.eval_flow_readback ? VK_ACCESS_2_TRANSFER_READ_BIT : 0ull);
            VkDependencyInfo fdone{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            fdone.memoryBarrierCount = 1; fdone.pMemoryBarriers = &flowDone;
            vkCmdPipelineBarrier2(cmd, &fdone);
            if (cfg.eval_flow_readback && pendingFlowReadbackSeq != 0ull && s.flowReadback.buf != VK_NULL_HANDLE) {
                VkBufferImageCopy reg{};
                reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                reg.imageExtent = {activeFlowW, activeFlowH, 1};
                vkCmdCopyImageToBuffer(cmd, s.flowImg.image, VK_IMAGE_LAYOUT_GENERAL, s.flowReadback.buf, 1, &reg);
                VkMemoryBarrier2 rbDone{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                rbDone.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                rbDone.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                rbDone.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
                rbDone.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
                VkDependencyInfo rbDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                rbDep.memoryBarrierCount = 1; rbDep.pMemoryBarriers = &rbDone;
                vkCmdPipelineBarrier2(cmd, &rbDep);
                s.flowReadbackSeq = pendingFlowReadbackSeq;
                s.flowReadbackW = activeFlowW;
                s.flowReadbackH = activeFlowH;
                s.hasFlowReadback = true;
                s.flowReadbackRan = true;
                pendingFlowReadbackSeq = 0ull;
            }
        } else {
            if (cfg.eval_flow_readback && pendingFlowReadbackSeq != 0ull) {
                s.flowReadbackSeq = pendingFlowReadbackSeq;
                s.hasFlowReadback = true;
                s.flowReadbackRan = false;
                pendingFlowReadbackSeq = 0ull;
            }
            if (queryPool && (direct || ionLiftReady)) {
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, queryPool, qBase + 2u);
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, queryPool, qBase + 3u);
            }
        }

        // r42 Step 1c: Stamp pre-scPre (COMPUTE_SHADER_BIT, before acquireSem wait) and
        // post-scPre (COLOR_ATTACHMENT_OUTPUT_BIT, after acquireSem wait + layout transition)
        // so swapchain image wait is separated from true recon fragment execution.
        if (queryPool) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, queryPool, qBase + 13u);
        }

        // Transition swapchain image -> GENERAL (or COLOR_ATTACHMENT_OPTIMAL) via Sync2
        VkImageMemoryBarrier2 scPre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
#ifdef _WIN32
        const bool isDxgiWin = dxgiWin.active;
#else
        const bool isDxgiWin = false;
#endif
        scPre.srcStageMask = isDxgiWin ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.srcAccessMask = VK_ACCESS_2_NONE;
        scPre.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        scPre.newLayout = caps.unified_image_layouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        if (isDxgiWin) {
            scPre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            scPre.dstQueueFamilyIndex = gfxFamily;
        }
        scPre.image = target.image;
        scPre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        preDep.imageMemoryBarrierCount = 1; preDep.pImageMemoryBarriers = &scPre;
        vkCmdPipelineBarrier2(cmd, &preDep);
        if (queryPool) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, queryPool, qBase + 12u);
        }

        // VK_KHR_dynamic_rendering — zero VkRenderPass / VkFramebuffer objects!
        VkRenderingAttachmentInfo colorAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        colorAtt.imageView = target.view;
        colorAtt.imageLayout = scPre.newLayout;
        colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {width, height}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &colorAtt;

        if (queryPool) vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, queryPool, qBase + 4u);
        vkCmdBeginRendering(cmd, &ri);
        VkViewport vp{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {width, height}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        VkDescriptorImageInfo dSrc{VK_NULL_HANDLE, s.activeSrcView ? s.activeSrcView : s.srcImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo dGui{VK_NULL_HANDLE, activeCorr.guideImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo dEdt{VK_NULL_HANDLE, activeCorr.editImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkImageView activeCmpView = (s.drawUsesDx12Compact && s.compactHostImg.view) ? s.compactHostImg.view : s.compactImg.view;
        VkDescriptorImageInfo dCmp{VK_NULL_HANDLE, activeCmpView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo dFlw{VK_NULL_HANDLE, s.flowImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo dFov{foveaUbo.buf, 0, sizeof(foveated::GpuWarp)};
        VkWriteDescriptorSet dw[6]{
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dSrc, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dGui, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dEdt, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dCmp, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dFlw, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &dFov, nullptr},
        };
        // Bit 2 of Frame::rounded (pc.reserved) signals 8x8 vs 16x16 flowImg lookup in reconstruct & warp shaders.
        if (flowUsed8x8) f.rounded |= 4;
        else f.rounded &= ~4;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, drawPipe);
        vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, drawPipeLayout, 0, 6, dw);
        vkCmdPushConstants(cmd, drawPipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Frame), &f);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        if (queryPool) vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, queryPool, qBase + 5u);

        if (verifyMode && verifyReadback.buf) {
            VkImageMemoryBarrier2 preRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            preRead.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            preRead.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            preRead.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            preRead.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            preRead.oldLayout = scPre.newLayout;
            preRead.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            preRead.image = target.image;
            preRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo rd{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            rd.imageMemoryBarrierCount = 1; rd.pImageMemoryBarriers = &preRead;
            vkCmdPipelineBarrier2(cmd, &rd);

            VkBufferImageCopy bic{};
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {width, height, 1};
            vkCmdCopyImageToBuffer(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, verifyReadback.buf, 1, &bic);

            VkImageMemoryBarrier2 postRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            postRead.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            postRead.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            postRead.dstStageMask = isDxgiWin ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
            postRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            postRead.newLayout = isDxgiWin ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            if (isDxgiWin) {
                postRead.srcQueueFamilyIndex = gfxFamily;
                postRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            }
            postRead.image = target.image;
            postRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            rd.pImageMemoryBarriers = &postRead;
            vkCmdPipelineBarrier2(cmd, &rd);
        } else {
            VkImageMemoryBarrier2 scPost{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            scPost.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            scPost.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            scPost.dstStageMask = isDxgiWin ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
            scPost.oldLayout = scPre.newLayout;
            scPost.newLayout = isDxgiWin ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            if (isDxgiWin) {
                scPost.srcQueueFamilyIndex = gfxFamily;
                scPost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            }
            scPost.image = target.image;
            scPost.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            postDep.imageMemoryBarrierCount = 1; postDep.pImageMemoryBarriers = &scPost;
            vkCmdPipelineBarrier2(cmd, &postDep);
        }

        if (queryPool) {
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, queryPool, qBase + 7u);
            s.hasTimestamps = true;
        }
        vk_check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer(draw)");
    }

    ApexRenderer(HWND hwnd, ID3D11Device* d3d11, int w, int h,
                 int g1w, int g1h, int g2w, int g2h,
                 const Config& userCfg, bool verify, int laneSel,
                 Clocks* clks, DirectStats* dirStats, Trial tr, Caps* outCaps)
        : cfg(userCfg), width(uint32_t(w)), height(uint32_t(h)),
          grid1W(uint32_t(std::max(0, g1w))), grid1H(uint32_t(std::max(0, g1h))),
          grid2W(uint32_t(g2w)), grid2H(uint32_t(g2h)),
          compactW(uint32_t(std::max(g1w, g2w))), compactH(uint32_t(std::max(0, g1h) + g2h)),
          flowW(uint32_t((g2w + 15) / 16)), flowH(uint32_t((g2h + 15) / 16)),
          flowImgW(userCfg.vk_flow_8x8 ? uint32_t((g2w + 7) / 8) : uint32_t((g2w + 15) / 16)),
          flowImgH(userCfg.vk_flow_8x8 ? uint32_t((g2h + 7) / 8) : uint32_t((g2h + 15) / 16)),
          gridBytes(uint32_t(g2w) * uint32_t(g2h) * 8u),
          verifyMode(verify), clocks(clks) {
        direct = dirStats;
        trial = tr;
        dx12AsyncDrawWaitMs.store(cfg.dx12_async_draw_wait_ms, std::memory_order_relaxed);
        swapFmt = cfg.hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_B8G8R8A8_UNORM;
        swapSpace = cfg.hdr ? VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;

        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        qpcMs = 1000.0 / double(freq.QuadPart);

        // 1. Acquire D3D11.5 / D3D12 interop on the capture adapter
        hr_check(d3d11->QueryInterface(IID_PPV_ARGS(&d3d11Dev5)), "ID3D11Device5");
        ComPtr<ID3D11DeviceContext> baseCtx;
        d3d11->GetImmediateContext(&baseCtx);
        hr_check(baseCtx.As(&d3d11Ctx4), "ID3D11DeviceContext4");
        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC adDesc{};
        hr_check(d3d11->QueryInterface(IID_PPV_ARGS(&dxgiDev)), "IDXGIDevice");
        hr_check(dxgiDev->GetAdapter(&adapter), "GetAdapter");
        hr_check(adapter->GetDesc(&adDesc), "AdapterDesc");
        hr_check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d12Dev)), "D3D12CreateDevice");

        // 2. Load native Vulkan 1.4 loader and select ONLY the native Qualcomm Adreno ICD
        dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) throw std::runtime_error("[vk-apex] vulkan-1.dll unavailable");
        auto getInst = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
        auto pCreateInst = reinterpret_cast<PFN_vkCreateInstance>(getInst(nullptr, "vkCreateInstance"));
        const char* iexts[] = {
            VK_KHR_SURFACE_EXTENSION_NAME,
            VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
            VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME,
            VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
        };
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "HexEn-VK-Apex";
        app.apiVersion = cfg.base_tier ? VK_API_VERSION_1_3 : VK_API_VERSION_1_4;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        ici.enabledExtensionCount = 4;
        ici.ppEnabledExtensionNames = iexts;
        vk_check(pCreateInst(&ici, nullptr, &instance), cfg.base_tier ? "vkCreateInstance(1.3)" : "vkCreateInstance(1.4)");

#define LOAD_I(fn) vk##fn = reinterpret_cast<PFN_vk##fn>(getInst(instance, "vk" #fn)); \
        if (!vk##fn) throw std::runtime_error("[vk-apex] missing vk" #fn);
        APEX_INST_FNS(LOAD_I)
#undef LOAD_I

        uint32_t pdCount = 0;
        vk_check(vkEnumeratePhysicalDevices(instance, &pdCount, nullptr), "EnumeratePhysicalDevices");
        std::vector<VkPhysicalDevice> pds(pdCount);
        vk_check(vkEnumeratePhysicalDevices(instance, &pdCount, pds.data()), "EnumeratePhysicalDevices");
        for (auto d : pds) {
            VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ident};
            VkPhysicalDeviceVulkan11Properties v11p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, &drv};
            VkPhysicalDeviceVulkan13Properties v13p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, &v11p};
            VkPhysicalDeviceImageProcessingPropertiesQCOM ipp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_PROPERTIES_QCOM, &v13p};
            VkPhysicalDeviceTileMemoryHeapPropertiesQCOM tmhp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_PROPERTIES_QCOM, &ipp};
            VkPhysicalDeviceExternalMemoryHostPropertiesEXT emhp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT, &tmhp};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                           cfg.base_tier ? static_cast<void*>(&ipp) : static_cast<void*>(&emhp)};
            vkGetPhysicalDeviceProperties2(d, &p2);
            if (p2.properties.vendorID == 0x5143 && ident.deviceLUIDValid &&
                std::memcmp(ident.deviceLUID, &adDesc.AdapterLuid, 8) == 0 &&
                std::strcmp(drv.driverName, "Dozen") != 0) {
                phys = d;
                caps.api_version = cfg.base_tier ? std::min(p2.properties.apiVersion, VK_API_VERSION_1_3) : p2.properties.apiVersion;
                caps.driver_version = p2.properties.driverVersion;
                caps.device_name = p2.properties.deviceName;
                caps.driver_info = drv.driverInfo;
                caps.subgroup_size = v11p.subgroupSize;
                caps.subgroup_stages = v11p.subgroupSupportedStages;
                caps.subgroup_ops = v11p.subgroupSupportedOperations;
                caps.min_subgroup_size = v13p.minSubgroupSize;
                caps.max_subgroup_size = v13p.maxSubgroupSize;
                caps.required_subgroup_size_stages = v13p.requiredSubgroupSizeStages;
                caps.qcom_max_box_w = ipp.maxBoxFilterBlockSize.width;
                caps.qcom_max_box_h = ipp.maxBoxFilterBlockSize.height;
                caps.qcom_tile_submit_boundary = !cfg.base_tier && (tmhp.queueSubmitBoundary != 0);
                caps.host_ptr_alignment = cfg.base_tier ? 4096u : emhp.minImportedHostPointerAlignment;
                tickMs = double(p2.properties.limits.timestampPeriod) * 1e-6;
                break;
            }
        }
        if (!phys) throw std::runtime_error("[vk-apex] Native Qualcomm Adreno Vulkan ICD not found on capture adapter");

        const bool baseTier = cfg.base_tier || (caps.api_version < VK_API_VERSION_1_4);
        caps.base_tier_active = baseTier;

        // 3. Query device extensions & feature structs (strict Vulkan 1.3 + ip1 only in baseTier!)
        uint32_t extCount = 0;
        vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, exts.data());
        auto hasExt = [&](const char* name) {
            return std::any_of(exts.begin(), exts.end(), [&](const auto& e) { return std::strcmp(e.extensionName, name) == 0; });
        };

        VkPhysicalDeviceImageProcessingFeaturesQCOM ip1f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM};
        VkPhysicalDeviceImageProcessing2FeaturesQCOM ip2f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_FEATURES_QCOM, &ip1f};
        VkPhysicalDeviceImageProcessing3FeaturesQCOM ip3f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_3_FEATURES_QCOM, &ip2f};
        VkPhysicalDeviceTileMemoryHeapFeaturesQCOM tmhf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM, &ip3f};
        VkPhysicalDeviceTilePropertiesFeaturesQCOM tpf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_PROPERTIES_FEATURES_QCOM, &tmhf};
        VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR flrf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR, &tpf};
        VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR uilf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR, &flrf};
        VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR isqf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INTERNALLY_SYNCHRONIZED_QUEUES_FEATURES_KHR, &uilf};
        VkPhysicalDevicePresentId2FeaturesKHR pid2f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR, &isqf};
        VkPhysicalDevicePresentWait2FeaturesKHR pw2f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR, &pid2f};
        VkPhysicalDevicePresentIdFeaturesKHR pidf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, baseTier ? static_cast<void*>(&ip1f) : static_cast<void*>(&pw2f)};
        VkPhysicalDevicePresentWaitFeaturesKHR pwf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, &pidf};
        VkPhysicalDeviceImageCompressionControlFeaturesEXT iccf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT, &pwf};
        VkPhysicalDeviceImageCompressionControlSwapchainFeaturesEXT iccsf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_FEATURES_EXT, &iccf};
        VkPhysicalDeviceVulkan14Features v14f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES, &iccsf};
        VkPhysicalDeviceVulkan13Features v13f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, baseTier ? static_cast<void*>(&iccsf) : static_cast<void*>(&v14f)};
        VkPhysicalDeviceVulkan12Features v12f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13f};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12f};
        vkGetPhysicalDeviceFeatures2(phys, &f2);

        caps.dynamic_rendering = (v13f.dynamicRendering != 0);
        caps.synchronization2 = (v13f.synchronization2 != 0);
        caps.subgroup_size_control = (v13f.subgroupSizeControl != 0);
        // Request a required subgroup size >= 64 on COMPUTE stage where Vulkan 1.3 subgroupSizeControl
        // supports it (important for Android/mobile drivers whose default subgroup size can vary).
        // Do NOT set VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT: spec VUID-02759
        // requires local_size_x % subgroupSize == 0, which is invalid for an 8x8 workgroup (local_size_x=8).
        if (!baseTier && caps.subgroup_size_control &&
            ((caps.required_subgroup_size_stages & VK_SHADER_STAGE_COMPUTE_BIT) != 0u) &&
            caps.min_subgroup_size > 0u && caps.max_subgroup_size >= 64u) {
            uint32_t req = std::max<uint32_t>(64u, caps.min_subgroup_size);
            uint32_t p2 = 64u;
            while (p2 < req && p2 < caps.max_subgroup_size) p2 <<= 1u;
            if (p2 >= caps.min_subgroup_size && p2 <= caps.max_subgroup_size) {
                caps.proxy_required_subgroup_size = p2;
            }
        }
        // vk_apex_proxy.comp's subgroup foveate-area QCOM box path requires COMPUTE stage,
        // VOTE|BALLOT|ARITHMETIC ops, and subgroupSize >= 64 (requested or reported) so an 8x8
        // workgroup fits in 1 subgroup (plus an in-shader gl_NumSubgroups != 1u exact fallback).
        // Under --vk-base-tier, explicitly use the non-subgroup proxy build to verify portability.
        constexpr uint32_t kReqSubgroupOps =
            VK_SUBGROUP_FEATURE_VOTE_BIT |
            VK_SUBGROUP_FEATURE_BALLOT_BIT |
            VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;
        caps.proxy_subgroup_ok = !baseTier &&
            ((caps.subgroup_stages & VK_SHADER_STAGE_COMPUTE_BIT) != 0u) &&
            ((caps.subgroup_ops & kReqSubgroupOps) == kReqSubgroupOps) &&
            ((caps.proxy_required_subgroup_size >= 64u) || (caps.subgroup_size >= 64u));
        caps.shader_float16 = (v12f.shaderFloat16 != 0);
        // r41 Step 1 (Section 10/22): Record real Adreno Vulkan 1.2/1.4 memory-model & descriptor
        // capabilities for Candidate C feasibility verification without assuming unsupported features.
        {
            char cbuf[256];
            std::snprintf(
                cbuf, sizeof(cbuf),
                "vmm=%d,vmmDevScope=%d,descIdx=%d,nonUniformImg=%d,runtimeArr=%d,bda=%d,timeline=%d,hostImgCopy=%d,calTs=%d,pw2=%d",
                int(v12f.vulkanMemoryModel != 0),
                int(v12f.vulkanMemoryModelDeviceScope != 0),
                int(v12f.descriptorIndexing != 0),
                int(v12f.shaderSampledImageArrayNonUniformIndexing != 0),
                int(v12f.runtimeDescriptorArray != 0),
                int(v12f.bufferDeviceAddress != 0),
                int(v12f.timelineSemaphore != 0),
                int(!baseTier && v14f.hostImageCopy != 0),
                int(hasExt(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)),
                int(!baseTier && hasExt(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME) && pw2f.presentWait2 != 0));
            lateApexCapsSummary = cbuf;
            std::fprintf(stderr, "[vk-apex] Late-Apex caps: %s\n", lateApexCapsSummary.c_str());
        }
        caps.present_id = !cfg.disable_present_wait && hasExt(VK_KHR_PRESENT_ID_EXTENSION_NAME) && (pidf.presentId != 0);
        caps.present_wait = !cfg.disable_present_wait && hasExt(VK_KHR_PRESENT_WAIT_EXTENSION_NAME) && (pwf.presentWait != 0);
        caps.acquire_unmodified = hasExt(VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME);
        caps.image_compression_control = hasExt(VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME) && (iccf.imageCompressionControl != 0);
        caps.swapchain_compression_control = hasExt(VK_EXT_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_EXTENSION_NAME) && (iccsf.imageCompressionControlSwapchain != 0);
        caps.calibrated_timestamps = !cfg.disable_calibrated_timestamps &&
                                     hasExt(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
        caps.qcom_box_filter = hasExt(VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME) && (ip1f.textureBoxFilter != 0);
        caps.qcom_block_match = hasExt(VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME) && (ip1f.textureBlockMatch != 0);
        caps.qcom_r8_block_match = caps.qcom_block_match &&
            hexen::vk_flow_steps::supports_r8_block_match(phys, vkGetPhysicalDeviceFormatProperties2);

        if (baseTier) {
            caps.push_descriptor_khr = hasExt(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
            caps.push_descriptor = caps.push_descriptor_khr;
            if (!caps.push_descriptor_khr) {
                throw std::runtime_error("[vk-apex] Vulkan 1.3 base-tier requires VK_KHR_push_descriptor");
            }
            caps.dynamic_rendering_local_read = false;
            caps.host_image_copy = false;
            caps.shader_subgroup_rotate = false;
            caps.unified_image_layouts = false;
            caps.internally_synchronized_queues = false;
            caps.fifo_latest_ready = false;
            caps.present_id2 = false;
            caps.present_wait2 = false;
            caps.external_memory_host = false;
            caps.qcom_block_match2 = false;
            caps.qcom_gather_linear = false;
            caps.qcom_tile_memory_heap = false;
            caps.qcom_tile_properties = false;
            caps.qcom_elapsed_timer = false;
            caps.cooperative_matrix = false;
        } else {
            caps.dynamic_rendering_local_read = (v14f.dynamicRenderingLocalRead != 0);
            caps.push_descriptor = (v14f.pushDescriptor != 0);
            caps.push_descriptor_khr = false;
            caps.host_image_copy = (v14f.hostImageCopy != 0);
            caps.shader_subgroup_rotate = (v14f.shaderSubgroupRotate != 0);
            caps.unified_image_layouts = hasExt(VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME) && (uilf.unifiedImageLayouts != 0);
            caps.internally_synchronized_queues = hasExt(VK_KHR_INTERNALLY_SYNCHRONIZED_QUEUES_EXTENSION_NAME) && (isqf.internallySynchronizedQueues != 0);
            caps.fifo_latest_ready = hasExt(VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME) && (flrf.presentModeFifoLatestReady != 0);
            caps.present_id2 = !cfg.disable_present_wait && hasExt(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && (pid2f.presentId2 != 0);
            caps.present_wait2 = !cfg.disable_present_wait && hasExt(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME) && (pw2f.presentWait2 != 0);
            caps.external_memory_host = hasExt(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
            caps.qcom_block_match2 = hasExt(VK_QCOM_IMAGE_PROCESSING_2_EXTENSION_NAME) && (ip2f.textureBlockMatch2 != 0);
            caps.qcom_gather_linear = hasExt(VK_QCOM_IMAGE_PROCESSING_3_EXTENSION_NAME) && (ip3f.imageGatherLinear != 0);
            caps.qcom_tile_memory_heap = hasExt(VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME) && (tmhf.tileMemoryHeap != 0);
            caps.qcom_tile_properties = hasExt(VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME) && (tpf.tileProperties != 0);
            caps.qcom_elapsed_timer = hasExt(VK_QCOM_ELAPSED_TIMER_QUERY_EXTENSION_NAME);
            caps.cooperative_matrix = hasExt(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
        }

        // Query memory properties + Heap 2 (VK_QCOM_tile_memory_heap)
        VkPhysicalDeviceMemoryProperties2 mp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
        vkGetPhysicalDeviceMemoryProperties2(phys, &mp2);
        memProps = mp2.memoryProperties;
        if (caps.qcom_tile_memory_heap) {
            for (uint32_t hi = 0; hi < memProps.memoryHeapCount; ++hi) {
                if (memProps.memoryHeaps[hi].flags & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) {
                    caps.qcom_tile_heap_bytes = memProps.memoryHeaps[hi].size;
                    for (uint32_t ti = 0; ti < memProps.memoryTypeCount; ++ti) {
                        if (memProps.memoryTypes[ti].heapIndex == hi) {
                            caps.qcom_tile_mem_type = ti;
                            break;
                        }
                    }
                    break;
                }
            }
        }

        // 4. Create Win32 Surface + discover queues
        VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        sci.hinstance = GetModuleHandleW(nullptr);
        sci.hwnd = hwnd;
        vk_check(vkCreateWin32SurfaceKHR(instance, &sci, nullptr, &surface), "vkCreateWin32SurfaceKHR");

        uint32_t qfCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qfCount);
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, qfs.data());
        gfxFamily = UINT32_MAX;
        computeFamily = UINT32_MAX;
        caps.queue_families.clear();
        caps.queue_families.reserve(qfCount);
        for (uint32_t i = 0; i < qfCount; ++i) {
            VkBool32 sup = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(phys, i, surface, &sup);
            hexen::vk_apex::Caps::QueueFamilyInfo qfi{};
            qfi.index = i;
            qfi.flags = uint32_t(qfs[i].queueFlags);
            qfi.queue_count = qfs[i].queueCount;
            qfi.presentable = (sup == VK_TRUE);
            caps.queue_families.push_back(std::move(qfi));
            if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && sup && gfxFamily == UINT32_MAX) {
                gfxFamily = i;
                tsMask = (qfs[i].timestampValidBits >= 64) ? ~0ull : ((1ull << qfs[i].timestampValidBits) - 1ull);
            }
            if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && computeFamily == UINT32_MAX) {
                computeFamily = i;
            }
        }
        if (gfxFamily == UINT32_MAX) throw std::runtime_error("[vk-apex] No presentable graphics queue");
        caps.queue_family_count = qfCount;
        caps.has_dedicated_compute_queue = (computeFamily != UINT32_MAX);
        hasDedicatedCompute = (computeFamily != UINT32_MAX && laneSel != 0);
        if (!hasDedicatedCompute) computeFamily = gfxFamily;
        dynamicSingleSubmit = cfg.single_submit;

        const bool hasFullScreenExclusive = hasExt(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
        const bool hasKhrGlobalPrio = hasExt("VK_KHR_global_priority");
        const bool hasExtGlobalPrio = hasExt("VK_EXT_global_priority");
        const bool hasGlobalPrioApi = (!baseTier && caps.api_version >= VK_API_VERSION_1_4) ||
                                      hasKhrGlobalPrio || hasExtGlobalPrio;
        if (hasGlobalPrioApi && vkGetPhysicalDeviceQueueFamilyProperties2) {
            std::vector<VkQueueFamilyGlobalPriorityProperties> gpps(
                qfCount, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES});
            std::vector<VkQueueFamilyProperties2> qf2(qfCount, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
            for (uint32_t i = 0; i < qfCount; ++i) qf2[i].pNext = &gpps[i];
            vkGetPhysicalDeviceQueueFamilyProperties2(phys, &qfCount, qf2.data());
            for (uint32_t i = 0; i < qfCount && i < caps.queue_families.size(); ++i) {
                for (uint32_t j = 0; j < gpps[i].priorityCount && j < VK_MAX_GLOBAL_PRIORITY_SIZE; ++j) {
                    caps.queue_families[i].global_priorities.push_back(uint32_t(gpps[i].priorities[j]));
                }
            }
            auto famSupportsHigh = [&](uint32_t fam) -> bool {
                if (fam >= qfCount) return false;
                for (uint32_t j = 0; j < gpps[fam].priorityCount && j < VK_MAX_GLOBAL_PRIORITY_SIZE; ++j) {
                    if (gpps[fam].priorities[j] == VK_QUEUE_GLOBAL_PRIORITY_HIGH) return true;
                }
                return false;
            };
            caps.global_priority_supported = famSupportsHigh(gfxFamily) &&
                (!hasDedicatedCompute || famSupportsHigh(computeFamily));
        }

        // r38 Step 6: Log every Vulkan queue family at startup (flags, count, present, global priorities).
        {
            auto fmtPrio = [](uint32_t p) -> const char* {
                switch (p) {
                    case VK_QUEUE_GLOBAL_PRIORITY_LOW: return "LOW";
                    case VK_QUEUE_GLOBAL_PRIORITY_MEDIUM: return "MEDIUM";
                    case VK_QUEUE_GLOBAL_PRIORITY_HIGH: return "HIGH";
                    case VK_QUEUE_GLOBAL_PRIORITY_REALTIME: return "REALTIME";
                    default: return "OTHER";
                }
            };
            std::string qsum;
            for (size_t qi = 0; qi < caps.queue_families.size(); ++qi) {
                const auto& qf = caps.queue_families[qi];
                if (qi > 0) qsum += "; ";
                std::string fl;
                if (qf.flags & VK_QUEUE_GRAPHICS_BIT) fl += 'G';
                if (qf.flags & VK_QUEUE_COMPUTE_BIT) fl += 'C';
                if (qf.flags & VK_QUEUE_TRANSFER_BIT) fl += 'T';
                if (qf.flags & VK_QUEUE_SPARSE_BINDING_BIT) fl += 'S';
                if (qf.flags & VK_QUEUE_PROTECTED_BIT) fl += 'P';
                if (fl.empty()) fl = "-";
                std::string ps;
                if (qf.global_priorities.empty()) {
                    ps = "unqueried";
                } else {
                    for (size_t pi = 0; pi < qf.global_priorities.size(); ++pi) {
                        if (pi > 0) ps += '|';
                        ps += fmtPrio(qf.global_priorities[pi]);
                    }
                }
                char qbuf[160];
                std::snprintf(qbuf, sizeof(qbuf), "qf%u[flags=%s(0x%x),count=%u,present=%d,prios=%s]",
                              qf.index, fl.c_str(), qf.flags, qf.queue_count, int(qf.presentable), ps.c_str());
                qsum += qbuf;
            }
            queueFamiliesSummary = std::move(qsum);
            std::fprintf(stderr, "[vk-apex] Queue families (%u, dedicatedCompute=%d): %s\n",
                         qfCount, int(caps.has_dedicated_compute_queue), queueFamiliesSummary.c_str());
        }

        // 5. Create logical device (Vulkan 1.4 Apex or Vulkan 1.3 + KHR_push_descriptor base tier)
        std::vector<const char*> dexts = {
            VK_KHR_SWAPCHAIN_EXTENSION_NAME,
            VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
        };
        auto addExt = [&](bool ok, const char* name) { if (ok) dexts.push_back(name); };
        addExt(baseTier && caps.push_descriptor_khr, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
        const bool wantHighPrio = cfg.high_priority && caps.global_priority_supported;
        if (wantHighPrio && (baseTier || caps.api_version < VK_API_VERSION_1_4)) {
            if (hasKhrGlobalPrio) dexts.push_back("VK_KHR_global_priority");
            else if (hasExtGlobalPrio) dexts.push_back("VK_EXT_global_priority");
        }
        addExt(hasFullScreenExclusive, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
        addExt(caps.fifo_latest_ready && cfg.use_fifo_latest, VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
        addExt(caps.unified_image_layouts, VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME);
        addExt(caps.internally_synchronized_queues, VK_KHR_INTERNALLY_SYNCHRONIZED_QUEUES_EXTENSION_NAME);
        addExt(caps.present_id2, VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
        addExt(caps.present_wait2, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
        addExt(!caps.present_id2 && caps.present_id, VK_KHR_PRESENT_ID_EXTENSION_NAME);
        addExt(!caps.present_wait2 && caps.present_wait, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        addExt(caps.acquire_unmodified, VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME);
        addExt(caps.external_memory_host, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
        addExt(caps.image_compression_control, VK_EXT_IMAGE_COMPRESSION_CONTROL_EXTENSION_NAME);
        addExt(caps.swapchain_compression_control, VK_EXT_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_EXTENSION_NAME);
        addExt(caps.calibrated_timestamps, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
        const bool wantFlowSteps = cfg.enable_flow_steps || cfg.enable_framewarp;
        const bool wantQcomIp1 = (caps.qcom_box_filter && cfg.use_qcom_box) ||
                                 (caps.qcom_r8_block_match && wantFlowSteps);
        addExt(wantQcomIp1, VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME);
        addExt(caps.qcom_tile_memory_heap && cfg.use_tile_memory, VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME);
        addExt(caps.qcom_tile_properties, VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME);

        void* pNext = nullptr;
        VkPhysicalDeviceVulkan11Features en11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        en11.storageBuffer16BitAccess = VK_TRUE;
        en11.pNext = pNext; pNext = &en11;

        VkPhysicalDeviceVulkan12Features en12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        en12.shaderFloat16 = caps.shader_float16 ? VK_TRUE : VK_FALSE;
        en12.timelineSemaphore = VK_TRUE;
        en12.pNext = pNext; pNext = &en12;

        VkPhysicalDeviceVulkan13Features en13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        en13.dynamicRendering = VK_TRUE;
        en13.synchronization2 = VK_TRUE;
        en13.subgroupSizeControl = caps.subgroup_size_control ? VK_TRUE : VK_FALSE;
        en13.pNext = pNext; pNext = &en13;

        VkPhysicalDeviceVulkan14Features en14{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
        if (!baseTier) {
            en14.pushDescriptor = VK_TRUE;
            en14.hostImageCopy = (caps.host_image_copy && cfg.use_host_image_copy) ? VK_TRUE : VK_FALSE;
            en14.dynamicRenderingLocalRead = caps.dynamic_rendering_local_read ? VK_TRUE : VK_FALSE;
            en14.pNext = pNext; pNext = &en14;
        }

        VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR enUil{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR, nullptr, VK_TRUE};
        if (caps.unified_image_layouts) { enUil.pNext = pNext; pNext = &enUil; }

        VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR enFlr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR, nullptr, VK_TRUE};
        if (caps.fifo_latest_ready && cfg.use_fifo_latest) { enFlr.pNext = pNext; pNext = &enFlr; }

        VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR enIsq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INTERNALLY_SYNCHRONIZED_QUEUES_FEATURES_KHR, nullptr, VK_TRUE};
        if (caps.internally_synchronized_queues) { enIsq.pNext = pNext; pNext = &enIsq; }

        VkPhysicalDevicePresentId2FeaturesKHR enPid2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR, nullptr, VK_TRUE};
        VkPhysicalDevicePresentWait2FeaturesKHR enPw2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR, nullptr, VK_TRUE};
        VkPhysicalDevicePresentIdFeaturesKHR enPid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, nullptr, VK_TRUE};
        VkPhysicalDevicePresentWaitFeaturesKHR enPw{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, nullptr, VK_TRUE};
        if (caps.present_id2) { enPid2.pNext = pNext; pNext = &enPid2; }
        else if (caps.present_id) { enPid.pNext = pNext; pNext = &enPid; }
        if (caps.present_wait2) { enPw2.pNext = pNext; pNext = &enPw2; }
        else if (caps.present_wait) { enPw.pNext = pNext; pNext = &enPw; }

        VkPhysicalDeviceImageProcessingFeaturesQCOM enIp1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM};
        enIp1.textureBoxFilter = (caps.qcom_box_filter && cfg.use_qcom_box) ? VK_TRUE : VK_FALSE;
        enIp1.textureBlockMatch = (caps.qcom_r8_block_match && wantFlowSteps) ? VK_TRUE : VK_FALSE;
        if (wantQcomIp1) { enIp1.pNext = pNext; pNext = &enIp1; }

        VkPhysicalDeviceTileMemoryHeapFeaturesQCOM enTmh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM, nullptr, VK_TRUE};
        if (caps.qcom_tile_memory_heap && cfg.use_tile_memory) { enTmh.pNext = pNext; pNext = &enTmh; }

        VkPhysicalDeviceTilePropertiesFeaturesQCOM enTp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_PROPERTIES_FEATURES_QCOM, nullptr, VK_TRUE};
        if (caps.qcom_tile_properties) { enTp.pNext = pNext; pNext = &enTp; }

        float qPrio = wantHighPrio ? 1.0f : 0.5f;
        // Strictly HIGH (512) only when explicitly opted in (--vk-high); NEVER REALTIME.
        VkDeviceQueueGlobalPriorityCreateInfo gpci{
            VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO, nullptr, VK_QUEUE_GLOBAL_PRIORITY_HIGH};
        VkDeviceQueueCreateInfo qcis[2]{};
        qcis[0] = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, wantHighPrio ? &gpci : nullptr,
                   caps.internally_synchronized_queues ? VkDeviceQueueCreateFlags(VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR) : 0u,
                   gfxFamily, 1, &qPrio};
        uint32_t qcCount = 1;
        if (hasDedicatedCompute) {
            qcis[1] = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, wantHighPrio ? &gpci : nullptr,
                       caps.internally_synchronized_queues ? VkDeviceQueueCreateFlags(VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR) : 0u,
                       computeFamily, 1, &qPrio};
            qcCount = 2;
        }

        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, pNext};
        dci.queueCreateInfoCount = qcCount;
        dci.pQueueCreateInfos = qcis;
        dci.enabledExtensionCount = uint32_t(dexts.size());
        dci.ppEnabledExtensionNames = dexts.data();
        VkResult devRes = vkCreateDevice(phys, &dci, nullptr, &dev);
        if (devRes != VK_SUCCESS && wantHighPrio) {
            // Clean fallback to MEDIUM global priority if driver/OS declines HIGH.
            qPrio = 0.5f;
            qcis[0].pNext = nullptr;
            qcis[1].pNext = nullptr;
            caps.high_priority_active = false;
            devRes = vkCreateDevice(phys, &dci, nullptr, &dev);
        } else if (devRes == VK_SUCCESS && wantHighPrio) {
            caps.high_priority_active = true;
        }
        vk_check(devRes, baseTier ? "vkCreateDevice(Vulkan 1.3 base-tier)" : "vkCreateDevice(Vulkan 1.4 Apex)");

#define LOAD_D(fn) vk##fn = reinterpret_cast<PFN_vk##fn>(vkGetDeviceProcAddr(dev, "vk" #fn)); \
        if (!vk##fn) throw std::runtime_error("[vk-apex] missing device vk" #fn);
        APEX_DEV_FNS(LOAD_D)
#undef LOAD_D
        vkCmdPushDescriptorSet = baseTier
            ? reinterpret_cast<PFN_vkCmdPushDescriptorSet>(vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR"))
            : reinterpret_cast<PFN_vkCmdPushDescriptorSet>(vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSet"));
        if (!vkCmdPushDescriptorSet) {
            vkCmdPushDescriptorSet = reinterpret_cast<PFN_vkCmdPushDescriptorSet>(vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR"));
        }
        if (!vkCmdPushDescriptorSet) throw std::runtime_error("[vk-apex] missing device vkCmdPushDescriptorSet(KHR)");

        if (!baseTier) {
            pCopyMemoryToImage = reinterpret_cast<PFN_vkCopyMemoryToImage>(vkGetDeviceProcAddr(dev, "vkCopyMemoryToImage"));
            pTransitionImageLayout = reinterpret_cast<PFN_vkTransitionImageLayout>(vkGetDeviceProcAddr(dev, "vkTransitionImageLayout"));
            pCmdBindTileMemoryQCOM = reinterpret_cast<PFN_vkCmdBindTileMemoryQCOM>(vkGetDeviceProcAddr(dev, "vkCmdBindTileMemoryQCOM"));
            pGetDynamicRenderingTilePropertiesQCOM = reinterpret_cast<PFN_vkGetDynamicRenderingTilePropertiesQCOM>(
                vkGetDeviceProcAddr(dev, "vkGetDynamicRenderingTilePropertiesQCOM"));
            pWaitForPresent2 = reinterpret_cast<PFN_vkWaitForPresent2KHR>(vkGetDeviceProcAddr(dev, "vkWaitForPresent2KHR"));
            pGetMemoryHostPointerProperties = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
                vkGetDeviceProcAddr(dev, "vkGetMemoryHostPointerPropertiesEXT"));
        }
        pWaitForPresent = reinterpret_cast<PFN_vkWaitForPresentKHR>(vkGetDeviceProcAddr(dev, "vkWaitForPresentKHR"));
        pGetCalibratedTimestamps = reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(dev, "vkGetCalibratedTimestampsKHR"));

        const VkDeviceQueueCreateFlags qFlags = caps.internally_synchronized_queues
            ? VkDeviceQueueCreateFlags(VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR) : 0u;
        VkDeviceQueueInfo2 qInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2, nullptr, qFlags, gfxFamily, 0};
        vkGetDeviceQueue2(dev, &qInfo, &gfxQueue);
        if (hasDedicatedCompute) {
            qInfo.queueFamilyIndex = computeFamily;
            vkGetDeviceQueue2(dev, &qInfo, &computeQueue);
        } else {
            computeQueue = gfxQueue;
        }
        if (!gfxQueue || !computeQueue) throw std::runtime_error("[vk-apex] vkGetDeviceQueue2 returned null queue");

        // Initialize calibrated CPU<->GPU clock bridge (periodically refreshed every 500 ms).
        // When VK_KHR_calibrated_timestamps is absent/disabled, fall back to a dedicated timeline
        // observer thread (drawDoneSem) that observes true fence completion immediately as draws retire.
        if (tickMs > 0.0 && qpcMs > 0.0) {
            drawClock.configure(tickMs, tsMask, qpcMs, 500.0);
        }
        const bool calibratedOk = refreshDrawClock(true);
        if (!calibratedOk || cfg.draw_complete_watch) {
            VkSemaphoreTypeCreateInfo dst{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
            VkSemaphoreCreateInfo dsci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &dst};
            if (vkCreateSemaphore(dev, &dsci, nullptr, &drawDoneSem) == VK_SUCCESS) {
                drawObsThread = std::thread([this]() {
                    for (;;) {
                        DrawObsItem item{};
                        {
                            std::unique_lock<std::mutex> lk(drawObsMu);
                            drawObsCv.wait(lk, [&]() { return drawObsQuit || !drawObsQueue.empty(); });
                            if (drawObsQuit && drawObsQueue.empty()) return;
                            item = drawObsQueue.front();
                            drawObsQueue.pop_front();
                        }
                        if (item.ticket == 0) continue;
                        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &drawDoneSem, &item.ticket};
                        const VkResult wr = vkWaitSemaphores(dev, &wi, 250000000ull);
                        if (wr == VK_SUCCESS && item.submitWallMs > 0.0) {
                            const double svc = std::max(0.0, nowMs() - item.submitWallMs);
                            if (svc < 500.0) {
                                {
                                    std::lock_guard<std::mutex> hlk(drawHostCompleteMu);
                                    if (drawHostCompleteMap.size() > 16384u) {
                                        drawHostCompleteMap.clear();
                                    }
                                    drawHostCompleteMap[item.ticket] = svc;
                                }
                                if (!drawClock.valid()) {
                                    lastDrawServiceMs.store(svc, std::memory_order_relaxed);
                                    const double g = lastRealGpuMs.load(std::memory_order_relaxed);
                                    if (g >= 0.0 && g < 200.0) {
                                        lastDrawQueueWaitMs.store(std::max(0.0, svc - g), std::memory_order_relaxed);
                                    }
                                }
                            }
                        }
                    }
                });
            }
        }
        if (cfg.late_apex_marker) {
            VkSemaphoreTypeCreateInfo mst{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
            VkSemaphoreCreateInfo msci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &mst};
            if (vkCreateSemaphore(dev, &msci, nullptr, &captureMarkerSem) == VK_SUCCESS) {
                captureMarkerEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (captureMarkerEvent) {
                    markerObsThread = std::thread([this]() {
                        uint64_t lastWaited = 0;
                        for (;;) {
                            uint64_t target = 0;
                            {
                                std::unique_lock<std::mutex> lk(markerObsMu);
                                markerObsCv.wait(lk, [&]() { return markerObsQuit || markerObsPendingSeq > lastWaited; });
                                if (markerObsQuit) return;
                                target = markerObsPendingSeq;
                            }
                            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &captureMarkerSem, &target};
                            if (vkWaitSemaphores(dev, &wi, 250000000ull) == VK_SUCCESS) {
                                captureMarkerCompleted.store(target, std::memory_order_release);
                                if (captureMarkerSeq.load(std::memory_order_acquire) == target) {
                                    SetEvent(captureMarkerEvent);
                                }
                            }
                            lastWaited = target;
                        }
                    });
                }
            }
        }

        // 6. Create Swapchain — Windows opt-in DXGI Flip-Model presenter (r43 Step 4) OR native VkSwapchainKHR.
        {
            RECT client{};
            if (!GetClientRect(hwnd, &client) || client.right != int(width) || client.bottom != int(height)) {
                const UINT visFlags = IsWindowVisible(hwnd) ? 0u : SWP_HIDEWINDOW;
                SetWindowPos(hwnd, nullptr, 0, 0, int(width), int(height),
                             SWP_ASYNCWINDOWPOS | SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | visFlags);
                const auto deadline = GetTickCount64() + 150;
                while (GetTickCount64() < deadline &&
                       (!GetClientRect(hwnd, &client) || client.right != int(width) || client.bottom != int(height))) {
                    Sleep(1);
                }
            }
        }
        bool winPresenterInitialized = false;
#ifdef _WIN32
        winPresenterInitialized = tryInitDxgiPresenter(hwnd, d3d11);
#endif
        if (!winPresenterInitialized) {
        VkSurfaceCapabilitiesKHR surfCaps{};
        const bool haveSurfCaps =
            (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &surfCaps) == VK_SUCCESS);
        const bool noPresentWaitExt = !caps.present_wait2 && !caps.present_wait;
        uint32_t minImgs = (noPresentWaitExt && !cfg.use_fifo_latest && cfg.present_wait_depth == 1) ? 2u : 3u;
        VkExtent2D swapExtent{width, height};
        if (haveSurfCaps) {
            minImgs = std::max(minImgs, surfCaps.minImageCount);
            if (surfCaps.maxImageCount > 0) minImgs = std::min(minImgs, surfCaps.maxImageCount);
            if (surfCaps.minImageExtent.width > 0 && surfCaps.maxImageExtent.width >= surfCaps.minImageExtent.width) {
                swapExtent.width = std::clamp(swapExtent.width, surfCaps.minImageExtent.width, surfCaps.maxImageExtent.width);
            }
            if (surfCaps.minImageExtent.height > 0 && surfCaps.maxImageExtent.height >= surfCaps.minImageExtent.height) {
                swapExtent.height = std::clamp(swapExtent.height, surfCaps.minImageExtent.height, surfCaps.maxImageExtent.height);
            }
        }
        uint32_t pmc = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pmc, nullptr);
        std::vector<VkPresentModeKHR> pms(pmc);
        vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pmc, pms.data());
        activePresentMode = VK_PRESENT_MODE_FIFO_KHR;
        if (caps.fifo_latest_ready && cfg.use_fifo_latest &&
            std::find(pms.begin(), pms.end(), VK_PRESENT_MODE_FIFO_LATEST_READY_KHR) != pms.end()) {
            activePresentMode = VK_PRESENT_MODE_FIFO_LATEST_READY_KHR;
        }

        VkImageCompressionControlEXT scComp{VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT};
        scComp.flags = VK_IMAGE_COMPRESSION_DEFAULT_EXT;
        VkSurfaceFullScreenExclusiveInfoEXT fsEx{VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT};
        fsEx.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
        VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        if (caps.swapchain_compression_control) {
            scComp.pNext = const_cast<void*>(sc.pNext);
            sc.pNext = &scComp;
        }
        if (hasFullScreenExclusive) {
            fsEx.pNext = const_cast<void*>(sc.pNext);
            sc.pNext = &fsEx;
        }
        if (caps.present_id2) sc.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
        if (caps.present_wait2) sc.flags |= VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
        sc.surface = surface;
        sc.minImageCount = minImgs;
        sc.imageFormat = swapFmt;
        sc.imageColorSpace = swapSpace;
        sc.imageExtent = swapExtent;
        sc.imageArrayLayers = 1;
        sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (verifyMode ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u);
        sc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sc.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        sc.presentMode = activePresentMode;
        sc.clipped = VK_TRUE;
        vk_check(vkCreateSwapchainKHR(dev, &sc, nullptr, &swapchain), "vkCreateSwapchainKHR");
        // Reset present-ID pacing trackers cleanly on swapchain creation/rebuild (r35 Step 5).
        presentId = 0;
        lastRealPresentId = 0;
        prevRealPresentId = 0;
        lastWaitPresentId = 0;
        lastPacedWaitId = 0;
        lastBeforeCaptureWaitMs = 0.0;

        uint32_t scCount = 0;
        vkGetSwapchainImagesKHR(dev, swapchain, &scCount, nullptr);
        std::vector<VkImage> scImgs(scCount);
        vkGetSwapchainImagesKHR(dev, swapchain, &scCount, scImgs.data());
        swapImages.resize(scCount);
        for (uint32_t i = 0; i < scCount; ++i) {
            swapImages[i].image = scImgs[i];
            VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            ivci.image = scImgs[i];
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = swapFmt;
            ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk_check(vkCreateImageView(dev, &ivci, nullptr, &swapImages[i].view), "vkCreateImageView(swap)");
            VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vk_check(vkCreateSemaphore(dev, &smci, nullptr, &swapImages[i].renderFinished), "vkCreateSemaphore(sc)");
        }
        } // end !winPresenterInitialized

        // Query live Adreno Dynamic Rendering tile size (telemetry!)
        if (caps.qcom_tile_properties && pGetDynamicRenderingTilePropertiesQCOM && !swapImages.empty()) {
            VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            att.imageView = swapImages[0].view;
            att.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {width, height}};
            ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &att;
            VkTilePropertiesQCOM tp{VK_STRUCTURE_TYPE_TILE_PROPERTIES_QCOM};
            if (pGetDynamicRenderingTilePropertiesQCOM(dev, &ri, &tp) == VK_SUCCESS) {
                caps.tile_width = tp.tileSize.width;
                caps.tile_height = tp.tileSize.height;
            }
        }

        // 7. Allocate on-chip Adreno GMEM Tile Memory (Heap 2, up to 8 MiB of 15.625 MiB!)
        if (caps.qcom_tile_memory_heap && cfg.use_tile_memory && caps.qcom_tile_mem_type != UINT32_MAX &&
            caps.qcom_tile_heap_bytes >= (4u << 20)) {
            const VkDeviceSize wantTile = std::min<VkDeviceSize>(caps.qcom_tile_heap_bytes, 8u << 20);
            VkMemoryAllocateInfo tmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            tmai.allocationSize = wantTile;
            tmai.memoryTypeIndex = caps.qcom_tile_mem_type;
            if (vkAllocateMemory(dev, &tmai, nullptr, &tileMem) == VK_SUCCESS) {
                tileMemBytes = wantTile;
            }
        }

        // 8. Command pools, pipeline cache, QCOM box-filter sampler, push-descriptor layouts & pipelines
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = gfxFamily;
        vk_check(vkCreateCommandPool(dev, &cpci, nullptr, &gfxPool), "vkCreateCommandPool(gfx)");
        if (hasDedicatedCompute) {
            cpci.queueFamilyIndex = computeFamily;
            vk_check(vkCreateCommandPool(dev, &cpci, nullptr, &computePool), "vkCreateCommandPool(compute)");
        } else {
            computePool = gfxPool;
        }

        VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        vk_check(vkCreatePipelineCache(dev, &pcci, nullptr, &pipeCache), "vkCreatePipelineCache");

        if (tickMs > 0.0) {
            VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qpci.queryCount = kFillQBase + 2u; // 14 timestamps x 3 slots + 2 fill timestamps (42..43)
            vkCreateQueryPool(dev, &qpci, nullptr, &queryPool);
        }

        if (caps.qcom_box_filter && cfg.use_qcom_box) {
            VkSamplerCreateInfo sciBox{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            sciBox.flags = VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM;
            sciBox.magFilter = VK_FILTER_NEAREST;
            sciBox.minFilter = VK_FILTER_NEAREST;
            sciBox.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sciBox.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sciBox.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sciBox.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            vk_check(vkCreateSampler(dev, &sciBox, nullptr, &boxSampler), "vkCreateSampler(QCOM box)");
        }
        {
            VkSamplerCreateInfo sciLin{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            sciLin.magFilter = VK_FILTER_LINEAR;
            sciLin.minFilter = VK_FILTER_LINEAR;
            sciLin.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sciLin.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sciLin.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sciLin.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            vk_check(vkCreateSampler(dev, &sciLin, nullptr, &linSampler), "vkCreateSampler(linear)");
        }

        auto makePushLayout = [&](const VkDescriptorSetLayoutBinding* bindings, uint32_t count,
                                  VkShaderStageFlags pcStages, VkDescriptorSetLayout& setL, VkPipelineLayout& pipeL) {
            VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            dsl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
            dsl.bindingCount = count;
            dsl.pBindings = bindings;
            vk_check(vkCreateDescriptorSetLayout(dev, &dsl, nullptr, &setL), "vkCreateDescriptorSetLayout(push)");
            VkPushConstantRange pcr{pcStages, 0, sizeof(Frame)};
            VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            plci.setLayoutCount = 1; plci.pSetLayouts = &setL;
            plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
            vk_check(vkCreatePipelineLayout(dev, &plci, nullptr, &pipeL), "vkCreatePipelineLayout");
        };

        // Proxy compute pipeline (QCOM box filter or fallback)
        const bool useBox = caps.qcom_box_filter && cfg.use_qcom_box;
        VkDescriptorSetLayoutBinding proxyB[5]{
            {0, useBox ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        makePushLayout(proxyB, 5, VK_SHADER_STAGE_COMPUTE_BIT, proxySetLayout, proxyPipeLayout);

        // Zero-Copy Adreno -> Hexagon ION Lift compute pipeline (4 push descriptors, 48-byte LiftPC)
        {
            VkDescriptorSetLayoutBinding liftB[4]{
                {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            };
            VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            dsl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
            dsl.bindingCount = 4; dsl.pBindings = liftB;
            vk_check(vkCreateDescriptorSetLayout(dev, &dsl, nullptr, &ionLiftSetLayout), "vkCreateDescriptorSetLayout(ionLift)");
            VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(LiftPC)};
            VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            plci.setLayoutCount = 1; plci.pSetLayouts = &ionLiftSetLayout;
            plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
            vk_check(vkCreatePipelineLayout(dev, &plci, nullptr, &ionLiftPipeLayout), "vkCreatePipelineLayout(ionLift)");
        }

        // Flow compute pipeline
        VkDescriptorSetLayoutBinding flowB[4]{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        makePushLayout(flowB, 4, VK_SHADER_STAGE_COMPUTE_BIT, flowSetLayout, flowPipeLayout);

        // Flow catch-up compute pipeline (Step 5 / r39 Track 2: +4 short-step SSBO bindings)
        VkDescriptorSetLayoutBinding flowCB[8]{
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        makePushLayout(flowCB, 8, VK_SHADER_STAGE_COMPUTE_BIT, flowCatchupSetLayout, flowCatchupPipeLayout);

        // Fragment reconstruct pipeline (VK_KHR_dynamic_rendering)
        VkDescriptorSetLayoutBinding drawB[6]{
            {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            {6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        };
        makePushLayout(drawB, 6, VK_SHADER_STAGE_FRAGMENT_BIT, drawSetLayout, drawPipeLayout);

        if (cfg.enable_framewarp) {
            VkDescriptorSetLayoutBinding warpB[7]{
                {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                {5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                {6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
            };
            makePushLayout(warpB, 7, VK_SHADER_STAGE_FRAGMENT_BIT, warpSetLayout, warpPipeLayout);
        }

        // Create compute pipelines
        {
            VkShaderModule pm = !useBox
                ? makeShader(vkApexProxyFallback_spv, sizeof(vkApexProxyFallback_spv))
                : (caps.proxy_subgroup_ok
                    ? makeShader(vkApexProxyBox_spv, sizeof(vkApexProxyBox_spv))
                    : makeShader(vkApexProxyBoxNoSubgroup_spv, sizeof(vkApexProxyBoxNoSubgroup_spv)));
            VkPipelineShaderStageRequiredSubgroupSizeCreateInfo reqSub{
                VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
            reqSub.requiredSubgroupSize = caps.proxy_required_subgroup_size;
            const bool attachReqSub = useBox && caps.proxy_subgroup_ok && (caps.proxy_required_subgroup_size >= 64u);
            VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            // Never set VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT (VUID-02759 invalid for local_size_x=8).
            cp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                        attachReqSub ? &reqSub : nullptr,
                        0, VK_SHADER_STAGE_COMPUTE_BIT, pm, "main", nullptr};
            cp.layout = proxyPipeLayout;
            vk_check(vkCreateComputePipelines(dev, pipeCache, 1, &cp, nullptr, &proxyPipe), "vkCreateComputePipelines(proxy)");
            vkDestroyShaderModule(dev, pm, nullptr);
            cp.stage.pNext = nullptr;

            VkShaderModule fm = cfg.wide_refine
                ? makeShader(vkApexFlowWide_spv, sizeof(vkApexFlowWide_spv))
                : makeShader(vkApexFlow_spv, sizeof(vkApexFlow_spv));
            cp.stage.module = fm;
            cp.layout = flowPipeLayout;
            vk_check(vkCreateComputePipelines(dev, pipeCache, 1, &cp, nullptr, &flowPipe), "vkCreateComputePipelines(flow)");
            vkDestroyShaderModule(dev, fm, nullptr);

            VkShaderModule fcm = makeShader(vkApexFlowCatchup_spv, sizeof(vkApexFlowCatchup_spv));
            cp.stage.module = fcm;
            cp.layout = flowCatchupPipeLayout;
            vk_check(vkCreateComputePipelines(dev, pipeCache, 1, &cp, nullptr, &flowCatchupPipe), "vkCreateComputePipelines(flowCatchup)");
            vkDestroyShaderModule(dev, fcm, nullptr);

            if (cfg.vk_flow_8x8) {
                VkShaderModule fcm8 = makeShader(vkApexFlowCatchup8x8_spv, sizeof(vkApexFlowCatchup8x8_spv));
                cp.stage.module = fcm8;
                cp.layout = flowCatchupPipeLayout;
                vk_check(vkCreateComputePipelines(dev, pipeCache, 1, &cp, nullptr, &flowCatchup8x8Pipe), "vkCreateComputePipelines(flowCatchup8x8)");
                vkDestroyShaderModule(dev, fcm8, nullptr);
            }

            VkShaderModule lm = makeShader(vkApexIonLift_spv, sizeof(vkApexIonLift_spv));
            cp.stage.module = lm;
            cp.layout = ionLiftPipeLayout;
            vk_check(vkCreateComputePipelines(dev, pipeCache, 1, &cp, nullptr, &ionLiftPipe), "vkCreateComputePipelines(ionLift)");
            vkDestroyShaderModule(dev, lm, nullptr);
        }

        // Create dynamic-rendering graphics pipeline (zero VkRenderPass!)
        {
            VkShaderModule vm = makeShader(vkApexFsVert_spv, sizeof(vkApexFsVert_spv));
            VkShaderModule fm = makeShader(vkApexReconstruct_spv, sizeof(vkApexReconstruct_spv));
            VkPipelineShaderStageCreateInfo stages[2]{
                {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", nullptr},
                {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main", nullptr},
            };
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = 1; vp.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineColorBlendAttachmentState cba{};
            cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            cb.attachmentCount = 1; cb.pAttachments = &cba;
            VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;

            VkPipelineRenderingCreateInfo prci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            prci.colorAttachmentCount = 1;
            prci.pColorAttachmentFormats = &swapFmt;

            VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prci};
            gp.stageCount = 2; gp.pStages = stages;
            gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
            gp.pViewportState = &vp; gp.pRasterizationState = &rs;
            gp.pMultisampleState = &ms; gp.pColorBlendState = &cb;
            gp.pDynamicState = &ds; gp.layout = drawPipeLayout;
            vk_check(vkCreateGraphicsPipelines(dev, pipeCache, 1, &gp, nullptr, &drawPipe), "vkCreateGraphicsPipelines(apex)");
            vkDestroyShaderModule(dev, fm, nullptr);
            if (cfg.enable_framewarp && warpPipeLayout != VK_NULL_HANDLE) {
                VkShaderModule wm = makeShader(vkApexWarp_spv, sizeof(vkApexWarp_spv));
                stages[1].module = wm;
                gp.layout = warpPipeLayout;
                vk_check(vkCreateGraphicsPipelines(dev, pipeCache, 1, &gp, nullptr, &warpPipe), "vkCreateGraphicsPipelines(warp)");
                vkDestroyShaderModule(dev, wm, nullptr);
            }
            vkDestroyShaderModule(dev, vm, nullptr);
        }

        // 9. Create shared D3D11->Vulkan capture timeline semaphore + proxy completion timeline
        {
            hr_check(d3d11Dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&captureFenceD3D)), "CreateFence(shared)");
            NtHandle fh;
            hr_check(captureFenceD3D->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fh.value), "CreateSharedHandle(fence)");
            VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
            VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
            vk_check(vkCreateSemaphore(dev, &smci, nullptr, &captureSem), "vkCreateSemaphore(capture)");
            VkImportSemaphoreWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
            imp.semaphore = captureSem;
            imp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
            imp.handle = fh.value;
            vk_check(vkImportSemaphoreWin32HandleKHR(dev, &imp), "vkImportSemaphoreWin32HandleKHR");

            vk_check(vkCreateSemaphore(dev, &smci, nullptr, &proxyDoneSem), "vkCreateSemaphore(proxyDone)");
            vk_check(vkCreateSemaphore(dev, &smci, nullptr, &stepDoneSem), "vkCreateSemaphore(stepDone)");
        }

        // Optional Step 4 Vulkan QCOM v1 R8 short-step motion engine (ordinary device memory, off by default)
        if (wantFlowSteps && caps.qcom_r8_block_match) {
            hexen::vk_flow_steps::FnTable fsFn{};
            fsFn.getPhysicalDeviceFormatProperties2 = vkGetPhysicalDeviceFormatProperties2;
            fsFn.createImage = vkCreateImage;
            fsFn.destroyImage = vkDestroyImage;
            fsFn.getImageMemoryRequirements = vkGetImageMemoryRequirements;
            fsFn.bindImageMemory = vkBindImageMemory;
            fsFn.createImageView = vkCreateImageView;
            fsFn.destroyImageView = vkDestroyImageView;
            fsFn.createBuffer = vkCreateBuffer;
            fsFn.destroyBuffer = vkDestroyBuffer;
            fsFn.getBufferMemoryRequirements = vkGetBufferMemoryRequirements;
            fsFn.bindBufferMemory = vkBindBufferMemory;
            fsFn.allocateMemory = vkAllocateMemory;
            fsFn.freeMemory = vkFreeMemory;
            fsFn.mapMemory = vkMapMemory;
            fsFn.unmapMemory = vkUnmapMemory;
            fsFn.invalidateMappedMemoryRanges = vkInvalidateMappedMemoryRanges;
            fsFn.createSampler = vkCreateSampler;
            fsFn.destroySampler = vkDestroySampler;
            fsFn.createDescriptorSetLayout = vkCreateDescriptorSetLayout;
            fsFn.destroyDescriptorSetLayout = vkDestroyDescriptorSetLayout;
            fsFn.createPipelineLayout = vkCreatePipelineLayout;
            fsFn.destroyPipelineLayout = vkDestroyPipelineLayout;
            fsFn.createShaderModule = vkCreateShaderModule;
            fsFn.destroyShaderModule = vkDestroyShaderModule;
            fsFn.createComputePipelines = vkCreateComputePipelines;
            fsFn.destroyPipeline = vkDestroyPipeline;
            fsFn.cmdBindPipeline = vkCmdBindPipeline;
            fsFn.cmdPushConstants = vkCmdPushConstants;
            fsFn.cmdPushDescriptorSet = vkCmdPushDescriptorSet;
            fsFn.cmdPipelineBarrier2 = vkCmdPipelineBarrier2;
            fsFn.cmdDispatch = vkCmdDispatch;
            fsFn.cmdDispatchIndirect = vkCmdDispatchIndirect;
            fsFn.cmdFillBuffer = vkCmdFillBuffer;
            fsFn.cmdWriteTimestamp2 = vkCmdWriteTimestamp2;

            hexen::vk_flow_steps::Engine::Config fsCfg{};
            fsCfg.width = grid2W;
            fsCfg.height = grid2H;
            fsCfg.allow_concurrent_queues = hasDedicatedCompute && !cfg.single_submit;
            fsCfg.queue_family_a = gfxFamily;
            fsCfg.queue_family_b = computeFamily;
            flowStepsEngine.init(dev, pipeCache, memProps, fsFn, fsCfg);
            flowStepsActive = flowStepsEngine.ready();
            flowCatchupActive = flowStepsActive && cfg.enable_flow_catchup;
        }

        // 10. Allocate 3 ring slots (strictly respecting queueSubmitBoundary=0 for GMEM tile heap!)
        // Keep s.compactImg 100% UBWC & GMEM-eligible even in --vk-dx12-input auto mode (zero cost
        // while inactive!). Allocate a tiny separate s.compactHostImg for host-uploaded DX12 frames.
        const bool wantDx12Input = (cfg.dx12_input_mode != hexen::vk_input::Mode::Off);
#ifdef _WIN32
        if (wantDx12Input) {
            // Auto mode strictly uses CopyReadback (DirectCpuVisible cost 6-8% game FPS in r32).
            const auto effReadback = (cfg.dx12_input_mode == hexen::vk_input::Mode::Auto)
                ? hexen::vk_input::ReadbackPath::CopyReadback
                : cfg.dx12_readback;
            try {
                if (cfg.dx12_fault_inject == hexen::vk_input::FaultInject::Init) {
                    throw std::runtime_error("[vk-dx12-input] injected init failure");
                }
                inputProducer = hexen::vk_input::make_dx12_input_producer(
                    d3d12Dev.Get(), captureFenceD3D.Get(), compactW, compactH, effReadback);
                if (inputProducer && cfg.dx12_test_delay_ms > 0) {
                    inputProducer->set_test_delay_ms(cfg.dx12_test_delay_ms);
                }
                dx12InputActive = (cfg.dx12_input_mode == hexen::vk_input::Mode::On) && bool(inputProducer);
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[vk-apex] DX12 input producer init failed (%s); continuing with Pure Vulkan proxy\n", e.what());
                inputProducer.reset();
                dx12InputActive = false;
                dx12DisabledFatal.store(true, std::memory_order_release);
                dx12Fallbacks.fetch_add(1, std::memory_order_relaxed);
            }
        }
#endif
        const bool alwaysDx12 = (cfg.dx12_input_mode == hexen::vk_input::Mode::On) && bool(inputProducer);
        const bool compactTileAllowed = !alwaysDx12 && !cfg.enable_framewarp && cfg.compact_in_tile_memory &&
                                        (tileMem != VK_NULL_HANDLE) &&
                                        (cfg.single_submit || caps.qcom_tile_submit_boundary);
        const bool flowTileAllowed = !cfg.enable_framewarp && !cfg.eval_flow_readback && (tileMem != VK_NULL_HANDLE);
        const VkImageUsageFlags gridUsage = VK_IMAGE_USAGE_SAMPLED_BIT |
            ((caps.host_image_copy && cfg.use_host_image_copy) ? VK_IMAGE_USAGE_HOST_TRANSFER_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        const VkImageUsageFlags compactUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const VkImageUsageFlags compactHostUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            ((caps.host_image_copy && cfg.use_host_image_copy) ? VK_IMAGE_USAGE_HOST_TRANSFER_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        const bool compactHostUbwc = !(caps.host_image_copy && cfg.use_host_image_copy);
        const VkBufferUsageFlags umaUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
            ((bool(inputProducer) && !(caps.host_image_copy && cfg.use_host_image_copy)) ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0u);
        const VkDeviceSize umaBytes = VkDeviceSize(compactW) * VkDeviceSize(compactH) * 8u;

        for (auto& s : slots) {
            importSharedSource(s, width, height);
            // Tile memory aliases across slots cleanly because each submit owns its own on-chip GMEM lifetime!
            VkDeviceSize tileOff = 0;
            s.compactImg = makeImage(compactW, compactH, VK_FORMAT_R16G16B16A16_SFLOAT,
                                     compactUsage,
                                     compactTileAllowed, &tileOff, true);
            if (inputProducer) {
                s.compactHostImg = makeImage(compactW, compactH, VK_FORMAT_R16G16B16A16_SFLOAT,
                                             compactHostUsage, false, nullptr, compactHostUbwc);
            }
            s.flowImg = makeImage(flowImgW, flowImgH, VK_FORMAT_R16G16B16A16_SFLOAT,
                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                      (cfg.eval_flow_readback ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u),
                                  flowTileAllowed, &tileOff, false);
            if (cfg.eval_flow_readback) {
                s.flowReadback = makeBuffer(VkDeviceSize(flowImgW) * VkDeviceSize(flowImgH) * 8u,
                                            VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true);
            }
            compactInTileMem = compactInTileMem || s.compactImg.inTileHeap;
            flowInTileMem = flowInTileMem || s.flowImg.inTileHeap;

            if (cfg.use_external_host_proxy && caps.external_memory_host && pGetMemoryHostPointerProperties) {
                s.umaProxy = makeExternalHostBuffer(umaBytes, umaUsage);
            } else {
                s.umaProxy = makeBuffer(umaBytes, umaUsage, true, true);
            }
            if (!(caps.host_image_copy && cfg.use_host_image_copy)) {
                s.gridStage = makeBuffer(VkDeviceSize(gridBytes) * 2u, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, false);
            }

            VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cbai.commandBufferCount = 1;
            cbai.commandPool = computePool;
            vk_check(vkAllocateCommandBuffers(dev, &cbai, &s.proxyCmd), "AllocCmd(proxy)");
            cbai.commandPool = cfg.single_submit ? gfxPool : computePool;
            vk_check(vkAllocateCommandBuffers(dev, &cbai, &s.stepCmd), "AllocCmd(step)");
            if (hasDedicatedCompute && !cfg.single_submit) {
                cbai.commandPool = gfxPool;
                vk_check(vkAllocateCommandBuffers(dev, &cbai, &s.stepGfxCmd), "AllocCmd(stepGfx)");
            } else {
                s.stepGfxCmd = s.stepCmd;
            }
            cbai.commandPool = gfxPool;
            vk_check(vkAllocateCommandBuffers(dev, &cbai, &s.drawCmd), "AllocCmd(draw)");

            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
            vk_check(vkCreateFence(dev, &fci, nullptr, &s.drawFence), "vkCreateFence(slot)");
            VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vk_check(vkCreateSemaphore(dev, &smci, nullptr, &s.imageAvail), "vkCreateSemaphore(avail)");
        }
        // Create 4-slot immutable correction resource ring (guide + edit RGBA16F pairs).
        // Keep uncompressed (allowUbwc=false) when host_image_copy writes directly from CPU.
        {
            const bool gridUbwc = !(caps.host_image_copy && cfg.use_host_image_copy);
            for (int ci = 0; ci < 4; ++ci) {
                corrRingImgs[ci].guideImg = makeImage(grid2W, grid2H, VK_FORMAT_R16G16B16A16_SFLOAT, gridUsage, false, nullptr, gridUbwc);
                corrRingImgs[ci].editImg  = makeImage(grid2W, grid2H, VK_FORMAT_R16G16B16A16_SFLOAT, gridUsage, false, nullptr, gridUbwc);
            }
            corrRing.reset();
            lastResidentGuideSlot = 0;
        }

        flowStatsBuf = makeBuffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false);
        if (flowStatsBuf.mapped) std::memset(flowStatsBuf.mapped, 0, 16);

        foveaUbo = makeBuffer(sizeof(foveated::GpuWarp), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false);
        if (foveaUbo.mapped) {
            std::memset(foveaUbo.mapped, 0, sizeof(foveated::GpuWarp));
            flushHostWrites(foveaUbo);
        }

        if (cfg.enable_framewarp && warpPipe != VK_NULL_HANDLE) {
            fillUbo = makeBuffer(sizeof(WarpFill), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false);
            if (fillUbo.mapped) std::memset(fillUbo.mapped, 0, sizeof(WarpFill));
            VkCommandBufferAllocateInfo fcb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            fcb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            fcb.commandBufferCount = 1;
            fcb.commandPool = gfxPool;
            vk_check(vkAllocateCommandBuffers(dev, &fcb, &fillCmd), "AllocCmd(fill)");
            VkFenceCreateInfo ffci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
            vk_check(vkCreateFence(dev, &ffci, nullptr, &fillFence), "vkCreateFence(fill)");
            VkSemaphoreCreateInfo fsm{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            vk_check(vkCreateSemaphore(dev, &fsm, nullptr, &fillImageAvail), "vkCreateSemaphore(fillAvail)");
        }

        if (verifyMode) {
            const VkDeviceSize rbBytes = VkDeviceSize(width) * VkDeviceSize(height) * (cfg.hdr ? 8u : 4u);
            verifyReadback = makeBuffer(rbBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true);
            verifyHostBuf.resize(size_t(rbBytes));
        }

        if (outCaps) *outCaps = caps;
        const bool fenceFallback = !caps.present_wait2 && !caps.present_wait;
        const char* presentLabel =
            activePresentMode == VK_PRESENT_MODE_FIFO_LATEST_READY_KHR ? "FIFO_LATEST_READY" :
            (cfg.present_wait_depth == 0 ? "FIFO(wait=0)" :
             (fenceFallback
                 ? (cfg.present_wait_depth == 1 ? "FIFO(fence=1)" : "FIFO(fence=2)")
                 : (cfg.present_wait_depth == 1 ? "FIFO(wait=1)" : "FIFO(wait=2)")));
        std::fprintf(stderr,
            "[vk-apex] Vulkan %s ready: %s | %s %ux%u | grid %ux%u+%ux%u | present=%s(%s) | prio=%s | "
            "baseTier=%d pushKHR=%d subgrp=%u(ok=%d,req=%u) qcomBox=%d(max=%ux%u,fovArea=%d) flowSteps=%d(inline=%d) flowCatchup=%d flow8x8=%d framewarp=%d dx12In=%s(%s) tileHeap=%s(%.1fMiB,compact=%d,flow=%d,tile=%ux%u) hostCopy=%d uil=%d skipSem=%d\n",
            baseTier ? "1.3-base" : "1.4",
            caps.device_name.c_str(),
            cfg.hdr ? "HDR-FP16" : (swapFmt == VK_FORMAT_R8G8B8A8_UNORM ? "SDR-RGBA8" : "SDR-BGRA8"),
            width, height,
            grid1W, grid1H, grid2W, grid2H,
            presentLabel, win_presenter_name(),
            caps.high_priority_active ? "HIGH" : "MEDIUM",
            int(baseTier), int(caps.push_descriptor_khr), caps.subgroup_size, int(caps.proxy_subgroup_ok), caps.proxy_required_subgroup_size,
            int(useBox), caps.qcom_max_box_w, caps.qcom_max_box_h, int(cfg.foveate_area),
            int(flowStepsActive), int(cfg.inline_gpu_flow_step), int(flowCatchupActive), int(flowCatchup8x8Pipe != VK_NULL_HANDLE),
            int(cfg.enable_framewarp && warpPipe != VK_NULL_HANDLE),
            hexen::vk_input::mode_name(cfg.dx12_input_mode),
            inputProducer ? hexen::vk_input::readback_name(inputProducer->readback_path()) : "none",
            tileMem ? "ON" : "OFF", double(tileMemBytes) / (1024.0 * 1024.0),
            int(compactInTileMem), int(flowInTileMem), caps.tile_width, caps.tile_height,
            int(caps.host_image_copy && cfg.use_host_image_copy), int(caps.unified_image_layouts),
            int(cfg.skip_ready_sem));
    }

    ~ApexRenderer() override {
        drain();
        if (obsThread.joinable()) {
            {
                std::lock_guard<std::mutex> lk(obsMu);
                obsQuit = true;
            }
            obsCv.notify_all();
            obsThread.join();
        }
        if (dx12ObsThread.joinable()) {
            {
                std::lock_guard<std::mutex> lk(dx12ObsMu);
                dx12ObsQuit = true;
            }
            dx12ObsCv.notify_all();
            dx12ObsThread.join();
        }
        if (drawObsThread.joinable()) {
            {
                std::lock_guard<std::mutex> lk(drawObsMu);
                drawObsQuit = true;
            }
            drawObsCv.notify_all();
            drawObsThread.join();
        }
        if (markerObsThread.joinable()) {
            {
                std::lock_guard<std::mutex> lk(markerObsMu);
                markerObsQuit = true;
            }
            markerObsCv.notify_all();
            markerObsThread.join();
        }
        if (captureMarkerEvent) CloseHandle(captureMarkerEvent);
        if (obsWakeEvent) CloseHandle(obsWakeEvent);
        if (dx12ObsWakeEvent) CloseHandle(dx12ObsWakeEvent);
        inputProducer.reset();
        if (dev) {
            vkDeviceWaitIdle(dev);
            flowStepsEngine.destroy();
            clear_ion_lift();
            destroyBuffer(foveaUbo);
            destroyBuffer(fillUbo);
            if (fillFence) vkDestroyFence(dev, fillFence, nullptr);
            if (fillImageAvail) vkDestroySemaphore(dev, fillImageAvail, nullptr);
            destroyBuffer(flowStatsBuf);
            destroyBuffer(verifyReadback);
            for (int i = 0; i < kCpuStepRing; ++i) destroyBuffer(cpuStepBufs[i]);
            for (auto& wi : wgcImports) {
                destroyImage(wi.img);
                wi.token.Reset();
                wi.d3d12.Reset();
            }
            for (auto& s : slots) {
                if (s.leaseRelease) s.leaseRelease();
                destroyImage(s.srcImg);
                destroyImage(s.compactImg);
                destroyImage(s.compactHostImg);
                destroyImage(s.flowImg);
                destroyBuffer(s.umaProxy);
                destroyBuffer(s.gridStage);
                destroyBuffer(s.flowReadback);
                if (s.drawFence) vkDestroyFence(dev, s.drawFence, nullptr);
                if (s.imageAvail) vkDestroySemaphore(dev, s.imageAvail, nullptr);
            }
            for (auto& ci : corrRingImgs) {
                destroyImage(ci.guideImg);
                destroyImage(ci.editImg);
            }
            corrRing.reset();
#ifdef _WIN32
            if (dxgiWin.active) {
                destroyDxgiPresenter();
            } else
#endif
            {
                for (auto& si : swapImages) {
                    if (si.view) vkDestroyImageView(dev, si.view, nullptr);
                    if (si.renderFinished) vkDestroySemaphore(dev, si.renderFinished, nullptr);
                }
                if (swapchain) vkDestroySwapchainKHR(dev, swapchain, nullptr);
            }
            if (captureSem) vkDestroySemaphore(dev, captureSem, nullptr);
            if (proxyDoneSem) vkDestroySemaphore(dev, proxyDoneSem, nullptr);
            if (stepDoneSem) vkDestroySemaphore(dev, stepDoneSem, nullptr);
            if (drawDoneSem) vkDestroySemaphore(dev, drawDoneSem, nullptr);
            if (captureMarkerSem) vkDestroySemaphore(dev, captureMarkerSem, nullptr);
            if (proxyPipe) vkDestroyPipeline(dev, proxyPipe, nullptr);
            if (ionLiftPipe) vkDestroyPipeline(dev, ionLiftPipe, nullptr);
            if (flowPipe) vkDestroyPipeline(dev, flowPipe, nullptr);
            if (flowCatchupPipe) vkDestroyPipeline(dev, flowCatchupPipe, nullptr);
            if (flowCatchup8x8Pipe) vkDestroyPipeline(dev, flowCatchup8x8Pipe, nullptr);
            if (drawPipe) vkDestroyPipeline(dev, drawPipe, nullptr);
            if (warpPipe) vkDestroyPipeline(dev, warpPipe, nullptr);
            if (proxyPipeLayout) vkDestroyPipelineLayout(dev, proxyPipeLayout, nullptr);
            if (ionLiftPipeLayout) vkDestroyPipelineLayout(dev, ionLiftPipeLayout, nullptr);
            if (flowPipeLayout) vkDestroyPipelineLayout(dev, flowPipeLayout, nullptr);
            if (flowCatchupPipeLayout) vkDestroyPipelineLayout(dev, flowCatchupPipeLayout, nullptr);
            if (drawPipeLayout) vkDestroyPipelineLayout(dev, drawPipeLayout, nullptr);
            if (warpPipeLayout) vkDestroyPipelineLayout(dev, warpPipeLayout, nullptr);
            if (proxySetLayout) vkDestroyDescriptorSetLayout(dev, proxySetLayout, nullptr);
            if (ionLiftSetLayout) vkDestroyDescriptorSetLayout(dev, ionLiftSetLayout, nullptr);
            if (flowSetLayout) vkDestroyDescriptorSetLayout(dev, flowSetLayout, nullptr);
            if (flowCatchupSetLayout) vkDestroyDescriptorSetLayout(dev, flowCatchupSetLayout, nullptr);
            if (drawSetLayout) vkDestroyDescriptorSetLayout(dev, drawSetLayout, nullptr);
            if (warpSetLayout) vkDestroyDescriptorSetLayout(dev, warpSetLayout, nullptr);
            if (boxSampler) vkDestroySampler(dev, boxSampler, nullptr);
            if (linSampler) vkDestroySampler(dev, linSampler, nullptr);
            if (pipeCache) vkDestroyPipelineCache(dev, pipeCache, nullptr);
            if (queryPool) vkDestroyQueryPool(dev, queryPool, nullptr);
            if (tileMem) vkFreeMemory(dev, tileMem, nullptr);
            if (computePool && computePool != gfxPool) vkDestroyCommandPool(dev, computePool, nullptr);
            if (gfxPool) vkDestroyCommandPool(dev, gfxPool, nullptr);
            vkDestroyDevice(dev, nullptr);
        }
        if (surface && instance) vkDestroySurfaceKHR(instance, surface, nullptr);
        if (instance) vkDestroyInstance(instance, nullptr);
        if (dll) FreeLibrary(dll);
    }

    // r35 Step 5: Responsive sliced FIFO present wait (10 ms slices up to 250 ms total),
    // checking stopRequested() between slices so stop/resize never block. Shared by both
    // beforeCapture() (when --vk-pace-before-capture is enabled) and present().
    VkResult waitPresentIdSliced(uint64_t waitId, uint64_t depth, int drawSlotForFence,
                                 bool& didWait, bool& aborted, double& outWaitMs) {
        didWait = false;
        aborted = false;
        outWaitMs = 0.0;
        if (waitId == 0u) return VK_SUCCESS;
        const bool useWait2 = (caps.present_wait2 && pWaitForPresent2);
        const bool useWait1 = (!useWait2 && caps.present_wait && pWaitForPresent);
        int fenceSlot = -1;
        if (!useWait2 && !useWait1) {
            if (realPresentsCompleted < depth) return VK_SUCCESS;
            const int targetSlot = (depth == 1u) ? lastDrawnSlot : prevDrawnSlot;
            if (targetSlot < 0 || targetSlot >= 3 || targetSlot == drawSlotForFence || !slots[targetSlot].drawFence) {
                return VK_SUCCESS;
            }
            fenceSlot = targetSlot;
        }

        const double tw0 = nowMs();
        constexpr double kBudgetMs = 250.0;
        constexpr uint64_t kSliceNs = 10000000ull; // 10 ms slices
        VkResult wr = VK_SUCCESS;
        for (;;) {
            if (stopRequested && stopRequested()) {
                aborted = true;
                return VK_SUCCESS;
            }
            const double elapsed = nowMs() - tw0;
            const double remMs = kBudgetMs - elapsed;
            const uint64_t sliceNs = (remMs <= 0.0)
                ? 0ull
                : std::min<uint64_t>(kSliceNs, uint64_t(std::ceil(remMs * 1000000.0)));
            if (useWait2) {
                VkPresentWait2InfoKHR pw{VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR, nullptr, waitId, sliceNs};
                wr = pWaitForPresent2(dev, swapchain, &pw);
                didWait = true;
            } else if (useWait1) {
                wr = pWaitForPresent(dev, swapchain, waitId, sliceNs);
                didWait = true;
            } else {
                wr = vkWaitForFences(dev, 1, &slots[fenceSlot].drawFence, VK_TRUE, sliceNs);
                didWait = true;
            }
            if (wr == VK_SUCCESS) {
                if (fenceSlot >= 0) harvestTimestamps(fenceSlot);
                break;
            }
            if (wr != VK_TIMEOUT) {
                break;
            }
            if ((nowMs() - tw0) >= kBudgetMs) {
                break;
            }
        }
        if (didWait && wr == VK_SUCCESS && cfg.present_wait_test_delay_ms > 0) {
            const double delayEnd = nowMs() + double(cfg.present_wait_test_delay_ms);
            while (nowMs() < delayEnd) {
                if (stopRequested && stopRequested()) {
                    aborted = true;
                    return VK_SUCCESS;
                }
                const double left = delayEnd - nowMs();
                if (left <= 0.0) break;
                Sleep(DWORD(std::min<double>(10.0, std::ceil(left))));
            }
        }
        if (didWait) {
            lastWaitPresentId = waitId;
            if (fenceSlot >= 0) ++presentFenceFallbackWaits;
            ++presentWaitCalls;
            if (wr == VK_TIMEOUT) ++presentWaitTimeouts;
            outWaitMs = std::max(0.0, nowMs() - tw0);
            pushRingSample(presentWaitSamples, presentWaitWriteIdx, outWaitMs);
            if (outWaitMs > presentWaitMaxMs) presentWaitMaxMs = outWaitMs;
            if (outWaitMs > 5.0) ++presentWaitOver5Ms;
            if (outWaitMs > 40.0) ++presentWaitOver40Ms;
        }
        return wr;
    }

    // AsyncVk interface
    bool beforeCapture() override {
        pollDx12SlotsNonBlocking();
        if (dev) retireLeases(false, -1, SIZE_MAX, false);
        const int dpMode = cfg.draw_pace_mode;
        // r40 Step 4b (Fence / Both): if the previous GPU draw itself is still unfinished on Adreno,
        // wait in responsive 5 ms slices BEFORE draining WGC so we capture the freshest game frame
        // instead of queueing a stale capture behind a stalled draw (0.000 ms wait when draw is done).
        if ((dpMode == 1 || dpMode == 3) && dev && lastDrawnSlot >= 0 && lastDrawnSlot < 3 &&
            slots[lastDrawnSlot].drawFence) {
            const VkFence f = slots[lastDrawnSlot].drawFence;
            const VkResult st = vkGetFenceStatus(dev, f);
            if (st == VK_SUCCESS) {
                ++drawFenceAlreadyReady;
            } else if (st == VK_NOT_READY) {
                const double tw0 = nowMs();
                constexpr double kFenceBudgetMs = 120.0;
                constexpr uint64_t kFenceSliceNs = 5000000ull; // 5 ms slices
                VkResult wr = VK_TIMEOUT;
                for (;;) {
                    if (stopRequested && stopRequested()) return true;
                    const double elapsed = nowMs() - tw0;
                    const double rem = kFenceBudgetMs - elapsed;
                    if (rem <= 0.0) break;
                    const uint64_t ns = uint64_t(std::min(rem, 5.0) * 1e6);
                    wr = vkWaitForFences(dev, 1, &f, VK_TRUE, std::min(kFenceSliceNs, std::max<uint64_t>(ns, 100000ull)));
                    if (wr == VK_SUCCESS || wr == VK_ERROR_DEVICE_LOST) break;
                }
                if (wr == VK_ERROR_DEVICE_LOST) {
                    throw std::runtime_error("vkWaitForFences(beforeCapture) failed (VK_ERROR_DEVICE_LOST)");
                }
                const double waitMs = std::max(0.0, nowMs() - tw0);
                ++drawFenceWaits;
                pushRingSample(drawFenceWaitSamples, drawFenceWaitWriteIdx, waitMs);
            } else if (st == VK_ERROR_DEVICE_LOST) {
                throw std::runtime_error("vkGetFenceStatus(beforeCapture) failed (VK_ERROR_DEVICE_LOST)");
            }
        }
        // r40 Step 4b (LateDepth1 / Both): when a recent draw's GPU time exceeded 10 ms,
        // temporarily drop pacing depth from 2 -> 1 in beforeCapture() until draws return on time.
        const bool wantLateDepth1 = (dpMode == 2 || dpMode == 3) && drawLateDepth1.want_depth1() &&
            activePresentMode != VK_PRESENT_MODE_FIFO_LATEST_READY_KHR &&
            cfg.present_wait_depth >= 2 && dev && swapchain && lastRealPresentId > 0u;
        if (wantLateDepth1 && lastRealPresentId > lastPacedWaitId) {
            bool didWait = false;
            bool aborted = false;
            double waitMs = 0.0;
            const VkResult wr = waitPresentIdSliced(lastRealPresentId, 1u, /*drawSlotForFence=*/-1,
                                                    didWait, aborted, waitMs);
            if (wr == VK_ERROR_DEVICE_LOST) {
                throw std::runtime_error("vkWaitForPresent(beforeCapture/lateDepth1) failed (VK_ERROR_DEVICE_LOST)");
            }
            if (wr == VK_ERROR_OUT_OF_DATE_KHR || wr == VK_ERROR_SURFACE_LOST_KHR) {
                return false;
            }
            if (aborted) return true;
            if (didWait) {
                lastPacedWaitId = lastRealPresentId;
                lastBeforeCaptureWaitMs = waitMs;
                ++paceBeforeCaptureWaits;
                ++drawLateDepth1Waits;
            }
            return true;
        }
        if (cfg.pace_before_capture &&
            activePresentMode != VK_PRESENT_MODE_FIFO_LATEST_READY_KHR &&
            cfg.present_wait_depth > 0 && dev && (swapchain
#ifdef _WIN32
            || dxgiWin.active
#endif
            )) {
#ifdef _WIN32
            if (dxgiWin.active) {
                if (dxgiWin.waitObj && !dxgiWin.waitConsumedForFrame) {
                    bool didWait = false;
                    bool aborted = false;
                    double waitMs = 0.0;
                    waitDxgiLatencySliced(didWait, aborted, waitMs);
                    if (aborted) return true;
                    if (didWait) {
                        lastBeforeCaptureWaitMs = waitMs;
                        ++paceBeforeCaptureWaits;
                    }
                }
                return true;
            }
#endif
            const uint64_t depth = uint64_t(cfg.present_wait_depth);
            const uint64_t waitId = (depth == 1u) ? lastRealPresentId : prevRealPresentId;
            if (waitId > 0u && waitId > lastPacedWaitId) {
                bool didWait = false;
                bool aborted = false;
                double waitMs = 0.0;
                const VkResult wr = waitPresentIdSliced(waitId, depth, /*drawSlotForFence=*/-1,
                                                        didWait, aborted, waitMs);
                if (wr == VK_ERROR_DEVICE_LOST) {
                    throw std::runtime_error("vkWaitForPresent(beforeCapture) failed (VK_ERROR_DEVICE_LOST)");
                }
                if (wr == VK_ERROR_OUT_OF_DATE_KHR || wr == VK_ERROR_SURFACE_LOST_KHR) {
                    return false;
                }
                if (aborted) return true;
                if (didWait) {
                    lastPacedWaitId = waitId;
                    lastBeforeCaptureWaitMs = waitMs;
                    ++paceBeforeCaptureWaits;
                }
            }
        }
        return true;
    }

    void hold(std::function<void()> release, unsigned poolSize) override {
        hold_slot(curSlot, std::move(release), poolSize);
    }

    void hold_slot(int slotIdx, std::function<void()> release, unsigned poolSize) override {
        if (!release) return;
        const int si = (slotIdx >= 0 && slotIdx < 3) ? slotIdx : curSlot;
        const auto& s = slots[si];
        if (!direct || !s.usingDirectWgc || poolSize < 2) {
            // Copy path already executed CopySubresourceRegion(d3d11Src, tex) + Signal + Flush()
            // on WGC's D3D11 immediate context, so the WGC frame can return immediately.
            release();
            if (direct) ++direct->released;
            return;
        }
        if (poolSize < 3) {
            // A 2-buffer WGC pool allows only 1 lease in flight, which forces synchronous depth-1
            // drawFence waits under heavy 3D GPU contention; switch future frames to copy fallback.
            directWgcSmallPool = true;
        }
        wgcCredits = std::max(1u, poolSize - 1u);
        // Retire oldest prior drawn lease(s) BEFORE pushing the new one so at least one WGC pool
        // buffer stays free for the next FrameArrived, while never retiring an undrawn active slot.
        retireLeases(false, -1, size_t(wgcCredits - 1u));
        wgcLeases.push_back({si, s.proxyTicket, s.dx12InFlightTicket, s.activeSrcImage, false, std::move(release)});
        direct->peak = std::max(direct->peak, uint64_t(wgcLeases.size()));
    }

    void release_slot_lease(int slotIdx) override {
        if (!dev || slotIdx < 0 || slotIdx >= 3) return;
        pollDx12SlotsNonBlocking();
        auto& s = slots[slotIdx];
        bool allDx12Done = true;
        for (auto it = wgcLeases.begin(); it != wgcLeases.end(); ) {
            if (it->slot != slotIdx) {
                ++it;
                continue;
            }
            if (it->drawSubmitted && s.drawFence) {
                vk_check(vkWaitForFences(dev, 1, &s.drawFence, VK_TRUE, 2000000000ull), "release_slot_lease(draw)");
            }
            if (fillFence != VK_NULL_HANDLE && fillSlot == slotIdx) {
                vk_check(vkWaitForFences(dev, 1, &fillFence, VK_TRUE, 2000000000ull), "release_slot_lease(fill)");
                harvestFillTimestamps();
                fillSlot = -1;
            }
            if (it->proxyTicket > 0) {
                uint64_t pt = it->proxyTicket;
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &proxyDoneSem, &pt};
                (void)vkWaitSemaphores(dev, &wi, 2000000000ull);
            }
            bool dxDone = (it->dx12Ticket == 0) || !inputProducer || dx12DisabledFatal.load(std::memory_order_acquire);
            if (!dxDone) {
                hexen::vk_input::ProducedSlot ps{};
                try {
                    dxDone = inputProducer->wait(slotIdx, it->dx12Ticket,
                                                 std::max<uint64_t>(250ull, cfg.dx12_stuck_timeout_ms), ps,
                                                 /*count_timeout=*/true, /*after_present_wait=*/true);
                    if (!dxDone) tripDx12Cooldown(false, it->dx12Ticket);
                } catch (const hexen::vk_input::DeviceRemovedError&) {
                    tripDx12Cooldown(true, it->dx12Ticket);
                    dxDone = true;
                } catch (...) {
                    tripDx12Cooldown(false, it->dx12Ticket);
                }
            }
            if (!dxDone) {
                // Step 3 safety: do NOT release WGC lease while DX12 job is still reading it!
                allDx12Done = false;
                ++it;
                continue;
            }
            auto fn = std::move(it->close);
            it = wgcLeases.erase(it);
            if (fn) fn();
            if (direct) ++direct->released;
        }
        if (s.proxyTicket > 0) {
            uint64_t pt = s.proxyTicket;
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &proxyDoneSem, &pt};
            (void)vkWaitSemaphores(dev, &wi, 500000000ull);
        }
        if (s.dx12InFlightTicket > 0 && inputProducer && !dx12DisabledFatal.load(std::memory_order_acquire)) {
            hexen::vk_input::ProducedSlot ps{};
            bool dxDone = false;
            try {
                dxDone = inputProducer->wait(slotIdx, s.dx12InFlightTicket,
                                             std::max<uint64_t>(250ull, cfg.dx12_stuck_timeout_ms), ps,
                                             /*count_timeout=*/true, /*after_present_wait=*/true);
                if (!dxDone) tripDx12Cooldown(false, s.dx12InFlightTicket);
            } catch (const hexen::vk_input::DeviceRemovedError&) {
                tripDx12Cooldown(true, s.dx12InFlightTicket);
                dxDone = true;
            } catch (...) {
                tripDx12Cooldown(false, s.dx12InFlightTicket);
            }
            if (dxDone) {
                s.dx12InFlightTicket = 0;
            } else {
                allDx12Done = false;
            }
        }
        if (allDx12Done && dx12ObsThread.joinable() &&
            (dx12ObsActiveSlot.load(std::memory_order_acquire) == slotIdx ||
             dx12ObsReadingSlot.load(std::memory_order_acquire) == slotIdx)) {
            std::unique_lock<std::mutex> lk(dx12ObsMu);
            dx12ObsIdleCv.wait_for(lk, std::chrono::milliseconds(std::max<uint64_t>(250ull, cfg.dx12_stuck_timeout_ms + 100ull)), [&]() {
                return dx12ObsQuit ||
                       (dx12ObsActiveSlot.load(std::memory_order_acquire) != slotIdx &&
                        dx12ObsReadingSlot.load(std::memory_order_acquire) != slotIdx);
            });
        }
        s.proxyTicket = 0;
        s.drawUsesDx12Compact = false;
        s.dx12JobSubmitted = false;
        s.dx12HostPtr = nullptr;
        if (allDx12Done) s.dx12InFlightTicket = 0;
        s.proxyRecorded = false;
        s.ionSlot = -1;
        s.ionToken = {};
    }

    uint64_t slot_proxy_ticket(int slotIdx) const override {
        if (slotIdx < 0 || slotIdx >= 3) return 0;
        // Return the monotonic per-capture frameSeq so slot identity stays invariant across
        // DX12 completion (which clears dx12InFlightTicket) and inline DX12->Vulkan timeout
        // fallback (which mints a fresh Vulkan proxyTicket), while strictly changing on reuse.
        return slots[slotIdx].frameSeq;
    }

    void drain() override {
        if (inputProducer) inputProducer->drain();
        if (dx12ObsThread.joinable()) {
            std::unique_lock<std::mutex> lk(dx12ObsMu);
            dx12ObsIdleCv.wait_for(lk, std::chrono::milliseconds(std::max<uint64_t>(500ull, cfg.dx12_stuck_timeout_ms + 250ull)), [&]() {
                return dx12ObsQuit || !dx12ObsBusy;
            });
        }
        for (int i = 0; i < 3; ++i) slots[i].dx12InFlightTicket = 0;
        if (!dev) return;
        vkDeviceWaitIdle(dev);
        retireLeases(true, -1);
        harvestFillTimestamps();
        fillSlot = -1;
        for (int i = 0; i < 3; ++i) {
            harvestTimestamps(i);
            if (slots[i].leaseRelease) { slots[i].leaseRelease(); slots[i].leaseRelease = nullptr; }
        }
    }

    int capture(ID3D11Texture2D* tex, int cx, int cy, const ReferenceSlots* reference, const MakeGrid& makeGrid) override {
        return capture_masked(tex, cx, cy, reference, makeGrid, 0u);
    }

    int capture_masked(ID3D11Texture2D* tex, int cx, int cy, const ReferenceSlots*, const MakeGrid&, uint32_t in_use_mask) override {
        if (obsErr) std::rethrow_exception(obsErr);
        pollDx12SlotsNonBlocking();
        // Step 3 safety: never reuse a ring slot whose source texture or readback buffer is still
        // referenced by an unfinished DX12 compute job or active DX12 observer! Because at most 1
        // DX12 job can be in flight, at least 2 of the 3 ring slots remain free for Pure Vulkan.
        uint32_t effMask = in_use_mask;
        for (int i = 0; i < 3; ++i) {
            if (slotHasUnfinishedDx12(i)) effMask |= (1u << uint32_t(i));
        }
        int chosen = -1;
        if (effMask == 0u) {
            chosen = (curSlot + 1) % 3;
        } else {
            // Prefer an unmasked slot whose drawFence is already retired to avoid stalling.
            for (int off = 1; off <= 3; ++off) {
                const int cand = (curSlot + off) % 3;
                if (effMask & (1u << uint32_t(cand))) continue;
                if (chosen < 0) chosen = cand;
                if (slots[cand].drawFence && vkGetFenceStatus(dev, slots[cand].drawFence) == VK_SUCCESS) {
                    chosen = cand;
                    break;
                }
            }
            if (chosen < 0) return -1;
        }
        curSlot = chosen;
        auto& s = slots[curSlot];
        if (injectFault && injectFault(2)) {
            if (stallCallback) stallCallback(true);
            throw std::runtime_error("vkWaitForFences(slot) failed (VK_ERROR_DEVICE_LOST / vk_injected_device_lost)");
        }
        const bool inj_timeout = injectFault && injectFault(1);
        VkResult lastFenceRes = VK_SUCCESS;
        hexen::resilience::VkFenceStallConfig stallCfg{};
        stallCfg.step_timeout_ns = stallStepNs > 0 ? stallStepNs : 100000000ull;
        stallCfg.hide_after_ms = stallHideMs > 0.0 ? stallHideMs : 250.0;
        stallCfg.fault_after_ms = stallFaultMs > 0.0 ? stallFaultMs : 2000.0;
        double stalledMs = 0.0;
        const auto waitOutcome = hexen::resilience::wait_fence_with_stall_policy(
            [&](uint64_t stepNs) -> int {
                if (inj_timeout) {
                    const DWORD sl = DWORD(std::clamp<uint64_t>(stepNs / 1000000ull, 5ull, 50ull));
                    Sleep(sl);
                    lastFenceRes = VK_TIMEOUT;
                    return 1;
                }
                lastFenceRes = vkWaitForFences(dev, 1, &s.drawFence, VK_TRUE, stepNs);
                if (lastFenceRes == VK_SUCCESS) return 0;
                if (lastFenceRes == VK_TIMEOUT) return 1;
                return -1;
            },
            [this]() { return nowMs(); },
            [&](bool hide) {
                if (stallCallback) stallCallback(hide);
            },
            [&]() { return stopRequested ? stopRequested() : false; },
            stallCfg,
            &stalledMs);
        if (waitOutcome == hexen::resilience::VkFenceWaitOutcome::Aborted) return -1;
        if (waitOutcome == hexen::resilience::VkFenceWaitOutcome::StalledTimeout) {
            if (direct) ++direct->timedOut;
            char msg[160];
            std::snprintf(msg, sizeof(msg),
                          "Vulkan fence wait stalled %.0fms > %.0fms (VK_TIMEOUT%s)",
                          stalledMs, stallCfg.fault_after_ms,
                          inj_timeout ? " / vk_injected_timeout" : "");
            throw std::runtime_error(msg);
        }
        if (waitOutcome == hexen::resilience::VkFenceWaitOutcome::DeviceError) {
            vk_check(lastFenceRes, "vkWaitForFences(slot)");
        }
        if (stalledMs >= stallCfg.hide_after_ms && direct) {
            ++direct->timedOut;
        }
        // Harvest timestamps for curSlot (and any other already-retired slots) cleanly.
        // True draw completion & queue wait are measured via calibrated GPU timestamps (or the
        // fallback drawDoneSem completion observer), NEVER by measuring slot-reuse wall elapsed!
        if (fillFence != VK_NULL_HANDLE && fillSlot == curSlot) {
            vk_check(vkWaitForFences(dev, 1, &fillFence, VK_TRUE, 2000000000ull), "vkWaitForFences(fillSlot)");
            harvestFillTimestamps();
            fillSlot = -1;
        } else if (fillFence != VK_NULL_HANDLE && fillSlot >= 0 && vkGetFenceStatus(dev, fillFence) == VK_SUCCESS) {
            harvestFillTimestamps();
            fillSlot = -1;
        }
        harvestTimestamps(curSlot);
        harvestCompletedSlotsNonBlocking();
        retireLeases(false, -1, SIZE_MAX, false);
        // Specifically retire any remaining lease belonging to curSlot without disturbing other active slots.
        for (auto it = wgcLeases.begin(); it != wgcLeases.end(); ) {
            if (it->slot != curSlot) { ++it; continue; }
            if (it->proxyTicket > 0) {
                uint64_t pt = it->proxyTicket;
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &proxyDoneSem, &pt};
                (void)vkWaitSemaphores(dev, &wi, 2000000000ull);
            }
            bool dxDone = (it->dx12Ticket == 0) || !inputProducer || dx12DisabledFatal.load(std::memory_order_acquire);
            if (!dxDone) {
                hexen::vk_input::ProducedSlot ps{};
                try {
                    dxDone = inputProducer->wait(curSlot, it->dx12Ticket,
                                                 std::max<uint64_t>(250ull, cfg.dx12_stuck_timeout_ms), ps,
                                                 /*count_timeout=*/true, /*after_present_wait=*/true);
                    if (!dxDone) tripDx12Cooldown(false, it->dx12Ticket);
                } catch (const hexen::vk_input::DeviceRemovedError&) {
                    tripDx12Cooldown(true, it->dx12Ticket);
                    dxDone = true;
                } catch (...) {
                    tripDx12Cooldown(false, it->dx12Ticket);
                }
            }
            if (!dxDone) {
                // Step 3 safety: never release lease after a timed-out DX12 wait!
                return -1;
            }
            auto fn = std::move(it->close);
            it = wgcLeases.erase(it);
            if (fn) fn();
            if (direct) ++direct->released;
        }
        while (obsReadingSlot.load(std::memory_order_acquire) == curSlot) SwitchToThread();
        while (dx12ObsReadingSlot.load(std::memory_order_acquire) == curSlot) SwitchToThread();
        // Ensure prior compute-queue proxyCmd / stepCmd for this slot have finished before resetting.
        if (s.proxyTicket > 0 && proxyDoneSem != VK_NULL_HANDLE) {
            uint64_t pv = 0;
            if (vkGetSemaphoreCounterValue(dev, proxyDoneSem, &pv) == VK_SUCCESS && pv < s.proxyTicket) {
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &proxyDoneSem, &s.proxyTicket};
                vk_check(vkWaitSemaphores(dev, &wi, 2000000000ull), "capture(proxyDoneSem)");
            }
        }
        if (s.stepTicket > 0 && stepDoneSem != VK_NULL_HANDLE) {
            uint64_t sv = 0;
            if (vkGetSemaphoreCounterValue(dev, stepDoneSem, &sv) == VK_SUCCESS && sv < s.stepTicket) {
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &stepDoneSem, &s.stepTicket};
                vk_check(vkWaitSemaphores(dev, &wi, 2000000000ull), "capture(stepDoneSem)");
            }
        }
        if (s.leaseRelease) { s.leaseRelease(); s.leaseRelease = nullptr; }

        // Direct zero-copy WGC import when available (eliminates 41.5 MiB Node-0 CopySubresourceRegion!),
        // with seamless fallback to cropped GPU-to-GPU copy into s.d3d11Src for non-shared surfaces.
        if (tryBindWgc(tex, s, cx, cy)) {
            ++captureSeq;
            hr_check(d3d11Ctx4->Signal(captureFenceD3D.Get(), captureSeq), "Signal(captureFence)");
            d3d11Ctx4->Flush();
        } else {
            s.activeSrcImage = s.srcImg.image;
            s.activeSrcView = s.srcImg.view;
            s.activeD3d12Src = s.d3d12Src.Get();
            s.originX = 0;
            s.originY = 0;
            s.usingDirectWgc = false;
            D3D11_BOX box{UINT(cx), UINT(cy), 0, UINT(cx) + width, UINT(cy) + height, 1};
            d3d11Ctx4->CopySubresourceRegion(s.d3d11Src.Get(), 0, 0, 0, 0, tex, 0, &box);
            ++captureSeq;
            hr_check(d3d11Ctx4->Signal(captureFenceD3D.Get(), captureSeq), "Signal(captureFence)");
            d3d11Ctx4->Flush();
        }
        if (direct) ++direct->frames;

        s.captureSeq = captureSeq;
        s.frameSeq = ++captureFrameSeq;
        s.captureWallMs = nowMs();
        s.proxyRecorded = false;
        s.proxyWasPiggybacked = false;
        s.proxyTicket = 0;
        s.drawUsesDx12Compact = false;
        s.dx12JobSubmitted = false;
        s.dx12InFlightTicket = 0;
        s.dx12SubmitWallMs = 0.0;
        s.dx12StuckReported = false;
        s.dx12HostPtr = nullptr;
        s.compactNeedsCopyFromUma = false;
        s.ionSlot = armedIonSlot;
        s.ionToken = armedIonToken;
        s.ionPC = armedIonPC;
        armedIonSlot = -1;
        armedIonToken = {};

        // Step 4 / r34 Step 3: Optional DX12 Async Compute (WDDM Node 1) input producer (--vk-dx12-input auto|on).
        // Pure Vulkan path runs completely unchanged when dx12InputActive is false, during cooldown,
        // or when 1 DX12 job is already in flight (busy -> non-blocking fallback to Vulkan!).
        if (dx12InputActive && inputProducer && !dx12DisabledFatal.load(std::memory_order_acquire) && s.activeD3d12Src) {
            const double nowSubmitMs = nowMs();
            if (nowSubmitMs < dx12CooldownUntilMs.load(std::memory_order_acquire)) {
                dx12CooldownSkips.fetch_add(1, std::memory_order_relaxed);
            } else {
                ++dx12SubmitAttemptCount;
                hexen::vk_input::FrameDesc fdesc{};
                fdesc.width = int(width);
                fdesc.height = int(height);
                fdesc.originX = s.originX;
                fdesc.originY = s.originY;
                fdesc.grid1W = int(grid1W);
                fdesc.grid1H = int(grid1H);
                fdesc.grid2W = int(grid2W);
                fdesc.grid2H = int(grid2H);
                fdesc.hdr = cfg.hdr;
                fdesc.white = inputWhite;
                fdesc.useAreaBox = (caps.qcom_box_filter && cfg.use_qcom_box);
                fdesc.foveateArea = cfg.foveate_area;
                fdesc.fovea = foveaState;
                fdesc.captureFenceValue = captureSeq;
                fdesc.skipWaitIfSignaled = cfg.dx12_skip_capture_wait;
                uint64_t dxTicket = 0;
                bool waitSkipped = false;
                bool submitted = false;
                try {
                    if (shouldInjectDx12Fault(hexen::vk_input::FaultInject::DeviceLost)) {
                        throw hexen::vk_input::DeviceRemovedError("[vk-dx12-input] injected DX12 device_lost on submit");
                    }
                    submitted = inputProducer->submit(curSlot, s.activeD3d12Src, fdesc, dxTicket, waitSkipped);
                } catch (const hexen::vk_input::DeviceRemovedError& e) {
                    std::fprintf(stderr, "[vk-apex] DX12 device removed on submit (%s); disabling DX12 input\n", e.what());
                    tripDx12Cooldown(true);
                    submitted = false;
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "[vk-apex] DX12 input submit error (%s); entering cooldown & using Pure Vulkan\n", e.what());
                    tripDx12Cooldown(false);
                    submitted = false;
                }
                if (submitted) {
                    s.dx12JobSubmitted = true;
                    s.dx12InFlightTicket = dxTicket;
                    s.dx12SubmitWallMs = nowSubmitMs;
                    s.dx12StuckReported = false;
                    s.drawUsesDx12Compact = false;
                    s.proxyTicket = 0;
                    s.proxyRecorded = true;
                    s.proxySubmitWallMs = nowSubmitMs;
                    s.ionSlot = -1;
                    s.ionToken = {};
                    s.hasIonLiftTs = false;
                    s.stepTicket = 0;
                    s.stepProduced = false;
                    s.hasStepTs = false;
                    if (waitSkipped && direct) ++direct->semSkipped;
                    ++proxyEarlyCount;
                    if (direct) ++direct->proxyEarly;
                    return curSlot;
                }
            }
        }
        if (!dynamicSingleSubmit) {
            submitPureVulkanProxy(curSlot);
        }
        return curSlot;
    }

    void submitPureVulkanProxy(int slotIdx) {
        if (slotIdx < 0 || slotIdx >= 3) return;
        auto& s = slots[slotIdx];
        const uint64_t capVal = s.captureSeq;
        // Early-proxy submit immediately on dedicated compute (or gfx) queue for lowest NPU offer latency!
        Frame pf{};
        pf.width = int(width); pf.height = int(height);
        pf.outWidth = int(width); pf.outHeight = int(height);
        pf.hdr = cfg.hdr ? 1 : 0;
        pf.white = inputWhite;
        pf.left = s.originX; pf.top = s.originY;
        pf.firstW = int(grid1W); pf.firstH = int(grid1H);
        pf.gridW = int(grid2W); pf.gridH = int(grid2H);

        vk_check(vkResetCommandBuffer(s.proxyCmd, 0), "ResetCmd(proxy)");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk_check(vkBeginCommandBuffer(s.proxyCmd, &bi), "BeginCmd(proxy)");
        if (queryPool) {
            vkCmdResetQueryPool(s.proxyCmd, queryPool, uint32_t(slotIdx) * kSlotQueries, 2);
            vkCmdResetQueryPool(s.proxyCmd, queryPool, uint32_t(slotIdx) * kSlotQueries + 8u, 2);
        }
        if (tileMem != VK_NULL_HANDLE && pCmdBindTileMemoryQCOM && compactInTileMem) {
            VkTileMemoryBindInfoQCOM tbi{VK_STRUCTURE_TYPE_TILE_MEMORY_BIND_INFO_QCOM, nullptr, tileMem};
            pCmdBindTileMemoryQCOM(s.proxyCmd, &tbi);
        }
        recordProxyInto(s.proxyCmd, slotIdx, s, pf, computeFamily);
        vk_check(vkEndCommandBuffer(s.proxyCmd), "EndCmd(proxy)");

        // Step 4d: record short step as a 2nd batch in the SAME vkQueueSubmit2 call with its own
        // timeline semaphore (stepDoneSem) so proxyDoneSem fires just as early for Hexagon V81!
        bool runStepBatch = false;
        const uint64_t prevStepSeq = stepSeq;
        s.stepTicket = 0;
        s.stepProduced = false;
        s.stepInlineInDraw = false;
        s.hasStepTs = false;
        if (flowStepsRunning() && !inlineFlowStepsActive()) {
            vk_check(vkResetCommandBuffer(s.stepCmd, 0), "ResetCmd(step)");
            vk_check(vkBeginCommandBuffer(s.stepCmd, &bi), "BeginCmd(step)");
            const uint32_t qStep = uint32_t(slotIdx) * kSlotQueries + 10u;
            if (queryPool && direct) vkCmdResetQueryPool(s.stepCmd, queryPool, qStep, 2);
            const auto rec = flowStepsEngine.record_from_uma_buffer(
                s.stepCmd, s.umaProxy.buf, compactW, grid1H,
                (queryPool && direct) ? queryPool : VK_NULL_HANDLE, qStep);
            vk_check(vkEndCommandBuffer(s.stepCmd), "EndCmd(step)");
            ++stepSeq;
            s.stepTicket = stepSeq;
            s.stepRingSlot = rec.step_slot;
            s.stepTileCount = rec.tile_count;
            s.stepProduced = rec.produced_step;
            s.hasStepTs = (queryPool != VK_NULL_HANDLE && direct != nullptr && rec.produced_step);
            if (rec.produced_step) {
                pushRecentStep(rec.step_slot, s.stepTicket);
            }
            runStepBatch = true;
        }

        // --vk-skip-ready-sem optimization (proven -92% proxy_start in R22!):
        // Skip external cross-API semaphore wait if D3D11 capture fence already reached capVal.
        bool waitCapture = true;
        if (cfg.skip_ready_sem) {
            if (s.usingDirectWgc) {
                const uint64_t d3dDone = captureFenceD3D->GetCompletedValue();
                if (d3dDone == UINT64_MAX) throw std::runtime_error("Capture D3D11 device lost");
                if (d3dDone >= capVal) {
                    waitCapture = false;
                    if (direct) ++direct->semSkipped;
                }
            } else {
                uint64_t doneVal = 0;
                if (vkGetSemaphoreCounterValue(dev, captureSem, &doneVal) == VK_SUCCESS && doneVal >= capVal) {
                    waitCapture = false;
                    if (direct) ++direct->semSkipped;
                }
            }
        }
        const uint64_t prevProxySeq = proxySeq;
        ++proxySeq;
        s.proxyTicket = proxySeq;

        // Enforce strict cross-queue monotonicity on proxyDoneSem & stepDoneSem (VUID-vkQueueSubmit2-value-03875)
        // when switching between gfxQueue (includeProxy / Tier-2) and dedicated computeQueue!
        VkSemaphoreSubmitInfo pWaits[2]{};
        uint32_t pwc = 0;
        if (waitCapture) {
            pWaits[pwc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, captureSem, capVal,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
        }
        if (hasDedicatedCompute && lastProxyOnGfx && prevProxySeq > 0) {
            pWaits[pwc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, proxyDoneSem, prevProxySeq,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
        }
        VkCommandBufferSubmitInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cmdInfo.commandBuffer = s.proxyCmd;
        VkSemaphoreSubmitInfo sigInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        sigInfo.semaphore = proxyDoneSem;
        sigInfo.value = proxySeq;
        sigInfo.stageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

        VkSemaphoreSubmitInfo stepWaitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, stepDoneSem, prevStepSeq,
                                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
        const bool waitPrevStep = runStepBatch && hasDedicatedCompute && lastStepOnGfx && prevStepSeq > 0;
        VkCommandBufferSubmitInfo stepCmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        stepCmdInfo.commandBuffer = s.stepCmd;
        VkSemaphoreSubmitInfo stepSigInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        stepSigInfo.semaphore = stepDoneSem;
        stepSigInfo.value = s.stepTicket;
        stepSigInfo.stageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

        VkSubmitInfo2 subs[2]{};
        subs[0] = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        subs[0].waitSemaphoreInfoCount = pwc;
        subs[0].pWaitSemaphoreInfos = pwc ? pWaits : nullptr;
        subs[0].commandBufferInfoCount = 1;
        subs[0].pCommandBufferInfos = &cmdInfo;
        subs[0].signalSemaphoreInfoCount = 1;
        subs[0].pSignalSemaphoreInfos = &sigInfo;
        if (runStepBatch) {
            subs[1] = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            subs[1].waitSemaphoreInfoCount = waitPrevStep ? 1u : 0u;
            subs[1].pWaitSemaphoreInfos = waitPrevStep ? &stepWaitInfo : nullptr;
            subs[1].commandBufferInfoCount = 1;
            subs[1].pCommandBufferInfos = &stepCmdInfo;
            subs[1].signalSemaphoreInfoCount = 1;
            subs[1].pSignalSemaphoreInfos = &stepSigInfo;
        }
        LARGE_INTEGER pQpc{};
        QueryPerformanceCounter(&pQpc);
        s.proxySubmitHostTick = uint64_t(pQpc.QuadPart);
        s.proxySubmitWallMs = double(pQpc.QuadPart) * qpcMs;
        vk_check(vkQueueSubmit2(computeQueue, runStepBatch ? 2u : 1u, subs, VK_NULL_HANDLE), "vkQueueSubmit2(proxy)");
        lastProxyOnGfx = false;
        if (runStepBatch) lastStepOnGfx = false;
        s.proxyRecorded = true;
        ++proxyEarlyCount;
        if (direct) ++direct->proxyEarly;
    }

    void* completed(int slotIdx) override {
        if (slotIdx < 0 || slotIdx >= 3) return nullptr;
        auto& s = slots[slotIdx];
        if (s.dx12JobSubmitted && s.dx12HostPtr) return s.dx12HostPtr;
        if (s.dx12JobSubmitted && s.dx12InFlightTicket > 0 && inputProducer && !dx12DisabledFatal.load(std::memory_order_acquire)) {
            hexen::vk_input::ProducedSlot ps{};
            try {
                if (inputProducer->poll(slotIdx, s.dx12InFlightTicket, ps)) {
                    s.dx12HostPtr = ps.host_rgba16f;
                    s.dx12InFlightTicket = 0;
                    return ps.host_rgba16f;
                }
            } catch (const hexen::vk_input::DeviceRemovedError&) {
                tripDx12Cooldown(true, s.dx12InFlightTicket);
            } catch (...) {
                tripDx12Cooldown(false, s.dx12InFlightTicket);
            }
        }
        if (!s.proxyTicket) return nullptr;
        uint64_t val = 0;
        if (vkGetSemaphoreCounterValue(dev, proxyDoneSem, &val) != VK_SUCCESS || val < s.proxyTicket) return nullptr;
        invalidateHostReads(s.umaProxy);
        if (s.ionSlot >= 0 && s.ionSlot < ionSlotCount) {
            invalidateHostReads(ionOutBufs[size_t(s.ionSlot)]);
        }
        return s.umaProxy.mapped;
    }

    void* await_proxy(int slotIdx, uint64_t timeout_ms = 500) override {
        if (slotIdx < 0 || slotIdx >= 3) return nullptr;
        auto& s = slots[slotIdx];
        const bool injectTimeoutNow = s.dx12JobSubmitted &&
            shouldInjectDx12Fault(hexen::vk_input::FaultInject::Timeout);
        if (s.dx12JobSubmitted && s.dx12HostPtr && !injectTimeoutNow) {
            s.drawUsesDx12Compact = true;
            return s.dx12HostPtr;
        }
        if (s.dx12JobSubmitted && (s.dx12InFlightTicket > 0 || injectTimeoutNow) && inputProducer && !dx12DisabledFatal.load(std::memory_order_acquire)) {
            hexen::vk_input::ProducedSlot ps{};
            bool waitOk = false;
            bool fatalLoss = false;
            // Sync mode needs the DX12 result before running Hexagon synchronously; keep its bounded
            // limit (120 ms) while NEVER zeroing dx12InFlightTicket on timeout so leases stay safe!
            const uint64_t dxWaitMs = std::min<uint64_t>(
                timeout_ms, std::max<uint64_t>(cfg.dx12_wait_timeout_ms * 3ull, 120ull));
            try {
                if (injectTimeoutNow) {
                    waitOk = false;
                    dx12TimeoutsExtra.fetch_add(1, std::memory_order_relaxed);
                } else if (shouldInjectDx12Fault(hexen::vk_input::FaultInject::DeviceLost)) {
                    throw hexen::vk_input::DeviceRemovedError("[vk-dx12-input] injected DX12 device_lost in Sync await_proxy");
                } else {
                    waitOk = inputProducer->wait(slotIdx, s.dx12InFlightTicket, dxWaitMs, ps) &&
                             ps.host_rgba16f != nullptr;
                }
            } catch (const hexen::vk_input::DeviceRemovedError& e) {
                std::fprintf(stderr, "[vk-apex] Sync DX12 device removed (%s); disabling DX12 input\n", e.what());
                waitOk = false;
                fatalLoss = true;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[vk-apex] Sync DX12 input fault (%s); falling back inline to Pure Vulkan\n", e.what());
                waitOk = false;
                fatalLoss = false;
            }
            if (waitOk) {
                if (ps.gpu_exec_ms > 0.0 && ps.gpu_exec_ms < 200.0) {
                    lastProxyGpuMs.store(ps.gpu_exec_ms, std::memory_order_relaxed);
                }
                s.drawUsesDx12Compact = true;
                s.dx12HostPtr = ps.host_rgba16f;
                s.dx12InFlightTicket = 0;
                return ps.host_rgba16f;
            }
            // Seamless inline Pure Vulkan fallback for THIS exact Sync frame; keep s.dx12InFlightTicket
            // alive so WGC leases and slot reuse wait for the still-running DX12 job!
            s.drawUsesDx12Compact = false;
            s.dx12JobSubmitted = false;
            s.dx12HostPtr = nullptr;
            s.proxyRecorded = false;
            tripDx12Cooldown(fatalLoss, s.dx12InFlightTicket);
            submitPureVulkanProxy(slotIdx);
        }
        if (!s.proxyTicket) return nullptr;
        uint64_t val = 0;
        if (vkGetSemaphoreCounterValue(dev, proxyDoneSem, &val) != VK_SUCCESS) return nullptr;
        if (val < s.proxyTicket) {
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &proxyDoneSem, &s.proxyTicket};
            const uint64_t ns = std::max<uint64_t>(1ull, timeout_ms) * 1000000ull;
            VkResult wr = vkWaitSemaphores(dev, &wi, ns);
            if (wr == VK_ERROR_DEVICE_LOST) {
                throw std::runtime_error("vkWaitSemaphores(await_proxy) failed (VK_ERROR_DEVICE_LOST)");
            }
            if (wr != VK_SUCCESS) return nullptr;
        }
        invalidateHostReads(s.umaProxy);
        if (s.ionSlot >= 0 && s.ionSlot < ionSlotCount) {
            invalidateHostReads(ionOutBufs[size_t(s.ionSlot)]);
        }
        return s.umaProxy.mapped;
    }

    Grids pack_target(uint64_t, Grids scratchGrids) override {
        return scratchGrids;
    }

    void render(Frame f, const void* guide, const void* edit, uint64_t version) override {
        render_slot(curSlot, f, guide, edit, version);
    }

    void render_slot(int slotIdx, Frame f, const void* guide, const void* edit, uint64_t version) override {
        pendingDrawSlot = (slotIdx >= 0 && slotIdx < 3) ? slotIdx : curSlot;
        pendingFrame = f;
        pendingGuide = guide;
        pendingEdit = edit;
        pendingVersion = version;
        hasPendingDraw = true;
    }

    bool tryClaimDelivery(uint64_t frameSeq, const std::shared_ptr<std::atomic<bool>>& delivered) {
        if (!delivered || delivered->exchange(true, std::memory_order_acq_rel)) return false;
        uint64_t prev = latestDeliveredFrameSeq.load(std::memory_order_acquire);
        while (frameSeq > prev) {
            if (latestDeliveredFrameSeq.compare_exchange_weak(
                    prev, frameSeq, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    void armVkObserver(int slotIdx, uint64_t ticket, uint64_t frameSeq,
                       hexen::vk_ion::SlotToken ionTok, HANDLE wake,
                       std::shared_ptr<Pickup> pickup,
                       std::shared_ptr<std::atomic<bool>> delivered,
                       bool afterPresentWait = false) {
        if (!wake || !ticket) return;
        if (!obsThread.joinable()) {
            DuplicateHandle(GetCurrentProcess(), wake, GetCurrentProcess(), &obsWakeEvent, EVENT_MODIFY_STATE, FALSE, 0);
            obsThread = std::thread([this]() {
                uint64_t seenSeq = 0;
                try {
                    for (;;) {
                        int slot = -1;
                        uint64_t vkTick = 0;
                        uint64_t fseq = 0;
                        bool afterWait = false;
                        hexen::vk_ion::SlotToken tok{};
                        std::shared_ptr<Pickup> cb;
                        std::shared_ptr<std::atomic<bool>> del;
                        {
                            std::unique_lock<std::mutex> lk(obsMu);
                            obsCv.wait(lk, [&]() { return obsQuit || obsSeq > seenSeq; });
                            if (obsQuit) return;
                            seenSeq = obsSeq;
                            slot = obsSlot;
                            vkTick = obsRequested;
                            fseq = obsFrameSeq;
                            afterWait = obsAfterPresentWait;
                            tok = obsIonToken;
                            cb = std::move(obsPickup);
                            del = std::move(obsDelivered);
                        }
                        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &proxyDoneSem, &vkTick};
                        VkResult wr = vkWaitSemaphores(dev, &wi, 250000000);
                        if (wr == VK_TIMEOUT) continue;
                        vk_check(wr, "observer vkWaitSemaphores");
                        // r35 Step 3: When !drawClock.valid() (fallback timer), NEVER pollute
                        // lastProxyServiceMs with a measurement armed AFTER a FIFO present wait!
                        if (!drawClock.valid() && !afterWait && slot >= 0 && slot < 3) {
                            const double subMs = slots[slot].proxySubmitWallMs;
                            if (subMs > 0.0) {
                                const double svc = nowMs() - subMs;
                                if (svc >= 0.0 && svc < 500.0) {
                                    lastProxyServiceMs.store(svc, std::memory_order_relaxed);
                                }
                            }
                        }
                        // r42 Step 5a: On Pure Vulkan under heavy GPU contention, back-to-back proxies
                        // from a delayed graphics-queue burst can drain < 2 ms apart. If a newer proxy
                        // was already armed (obsSeq > seenSeq) AND has already completed on the GPU,
                        // skip delivering the stale superseded frame so Hexagon V81 does not burn an
                        // inference that the newer frame would overwrite before the next display.
                        {
                            uint64_t newerTick = 0;
                            bool hasNewer = false;
                            {
                                std::lock_guard<std::mutex> lk(obsMu);
                                if (!obsQuit && obsSeq > seenSeq && obsRequested > vkTick) {
                                    hasNewer = true;
                                    newerTick = obsRequested;
                                }
                            }
                            if (hasNewer) {
                                uint64_t curDone = 0;
                                if (vkGetSemaphoreCounterValue(dev, proxyDoneSem, &curDone) == VK_SUCCESS &&
                                    curDone >= newerTick) {
                                    if (direct) ++direct->superseded;
                                    continue;
                                }
                            }
                        }
                        if (slot >= 0 && slot < 3 && tryClaimDelivery(fseq, del)) {
                            std::lock_guard<std::mutex> plk(pickupInvokeMu);
                            if (cb && *cb) {
                                obsReadingSlot.store(slot, std::memory_order_release);
                                auto& sl = slots[slot];
                                invalidateHostReads(sl.umaProxy);
                                const int ionIdx = tok.valid() ? tok.slot : sl.ionSlot;
                                if (ionIdx >= 0 && ionIdx < ionSlotCount) {
                                    invalidateHostReads(ionOutBufs[size_t(ionIdx)]);
                                }
                                pickedIonToken = tok;
                                pickedIonSlot.store(ionIdx, std::memory_order_release);
                                {
                                    const double doneMs = nowMs();
                                    LastPickupTiming pt{};
                                    pt.valid = (sl.proxySubmitWallMs > 0.0);
                                    pt.piggybacked = sl.proxyWasPiggybacked;
                                    pt.via_dx12 = false;
                                    if (sl.captureWallMs > 0.0 && sl.proxySubmitWallMs >= sl.captureWallMs) {
                                        pt.capture_to_proxy_submit_ms = sl.proxySubmitWallMs - sl.captureWallMs;
                                    }
                                    if (sl.proxySubmitWallMs > 0.0 && doneMs >= sl.proxySubmitWallMs) {
                                        pt.proxy_wall_ms = doneMs - sl.proxySubmitWallMs;
                                    }
                                    const double pg = lastProxyGpuMs.load(std::memory_order_relaxed);
                                    pt.proxy_gpu_ms = (pg > 0.0) ? pg : -1.0;
                                    const double ilg = (ionIdx >= 0) ? lastIonLiftMs.load(std::memory_order_relaxed) : 0.0;
                                    pt.ion_lift_gpu_ms = (ilg > 0.0) ? ilg : 0.0;
                                    if (pt.proxy_wall_ms >= 0.0) {
                                        const double execMs = (pt.proxy_gpu_ms > 0.0 ? pt.proxy_gpu_ms : 0.0) + pt.ion_lift_gpu_ms;
                                        pt.gpu_queue_wait_ms = std::max(0.0, pt.proxy_wall_ms - execMs);
                                    }
                                    lastPickupTiming = pt;
                                }
                                (*cb)(sl.umaProxy.mapped);
                                lastPickupTiming = {};
                                pickedIonSlot.store(-1, std::memory_order_release);
                                pickedIonToken = {};
                                obsReadingSlot.store(-1, std::memory_order_release);
                            } else if (obsWakeEvent) {
                                SetEvent(obsWakeEvent);
                            }
                        }
                    }
                } catch (...) {
                    pickedIonSlot.store(-1, std::memory_order_release);
                    pickedIonToken = {};
                    obsReadingSlot.store(-1, std::memory_order_release);
                    obsErr = std::current_exception();
                }
            });
        }
        {
            std::lock_guard<std::mutex> lk(obsMu);
            if (obsWakeEvent) ResetEvent(obsWakeEvent);
            obsSlot = slotIdx;
            obsFrameSeq = frameSeq;
            obsAfterPresentWait = afterPresentWait;
            obsIonToken = ionTok;
            obsPickup = std::move(pickup);
            obsDelivered = std::move(delivered);
            obsRequested = ticket;
            ++obsSeq;
        }
        obsCv.notify_one();
    }

    void armDx12Observer(int slotIdx, uint64_t dxTicket, uint64_t frameSeq,
                         void* alreadyReadyPtr, HANDLE wake,
                         std::shared_ptr<Pickup> pickup,
                         std::shared_ptr<std::atomic<bool>> delivered) {
        if (!wake || (!alreadyReadyPtr && !dxTicket)) return;
        if (!dx12ObsThread.joinable()) {
            DuplicateHandle(GetCurrentProcess(), wake, GetCurrentProcess(), &dx12ObsWakeEvent, EVENT_MODIFY_STATE, FALSE, 0);
            dx12ObsThread = std::thread([this]() {
                uint64_t seenSeq = 0;
                for (;;) {
                    int slot = -1;
                    uint64_t dxTick = 0;
                    uint64_t fseq = 0;
                    void* readyPtr = nullptr;
                    std::shared_ptr<Pickup> cb;
                    std::shared_ptr<std::atomic<bool>> del;
                    {
                        std::unique_lock<std::mutex> lk(dx12ObsMu);
                        dx12ObsCv.wait(lk, [&]() { return dx12ObsQuit || dx12ObsSeq > seenSeq; });
                        if (dx12ObsQuit) {
                            dx12ObsBusy = false;
                            dx12ObsActiveSlot.store(-1, std::memory_order_release);
                            dx12ObsActiveTicket.store(0, std::memory_order_release);
                            dx12ObsIdleCv.notify_all();
                            return;
                        }
                        seenSeq = dx12ObsSeq;
                        slot = dx12ObsSlot;
                        dxTick = dx12ObsTicket;
                        fseq = dx12ObsFrameSeq;
                        readyPtr = dx12ObsReadyPtr;
                        cb = std::move(dx12ObsPickup);
                        del = std::move(dx12ObsDelivered);
                    }
                    void* proxyPtr = readyPtr;
                    bool proceed = true;
                    if (!proxyPtr && inputProducer) {
                        if (dx12DisabledFatal.load(std::memory_order_acquire)) {
                            proceed = false;
                        } else {
                            hexen::vk_input::ProducedSlot ps{};
                            bool ok = false;
                            try {
                                ok = inputProducer->wait(slot, dxTick, cfg.dx12_stuck_timeout_ms, ps) &&
                                     ps.host_rgba16f != nullptr;
                            } catch (const hexen::vk_input::DeviceRemovedError&) {
                                tripDx12Cooldown(true, dxTick);
                                proceed = false;
                            } catch (...) {
                                tripDx12Cooldown(false, dxTick);
                                proceed = false;
                            }
                            if (proceed) {
                                if (!ok) {
                                    // Job still unfinished after ~250 ms -> real failure -> 5 s cooldown!
                                    tripDx12Cooldown(false, dxTick);
                                    proceed = false;
                                } else {
                                    proxyPtr = ps.host_rgba16f;
                                    if (ps.gpu_exec_ms > 0.0 && ps.gpu_exec_ms < 200.0) {
                                        lastProxyGpuMs.store(ps.gpu_exec_ms, std::memory_order_relaxed);
                                    }
                                }
                            }
                        }
                    }
                    // Step 2: NEVER mutate slots[slot] from dx12ObsThread (only the present thread
                    // writes Slot fields); pass proxyPtr directly into the pickup callback!
                    if (proceed && proxyPtr && slot >= 0 && slot < 3 && tryClaimDelivery(fseq, del)) {
                        std::lock_guard<std::mutex> plk(pickupInvokeMu);
                        if (cb && *cb) {
                            dx12ObsReadingSlot.store(slot, std::memory_order_release);
                            pickedIonToken = {};
                            pickedIonSlot.store(-1, std::memory_order_release);
                            {
                                const double doneMs = nowMs();
                                const auto& sl = slots[slot];
                                LastPickupTiming pt{};
                                pt.valid = (sl.dx12SubmitWallMs > 0.0);
                                pt.piggybacked = false;
                                pt.via_dx12 = true;
                                if (sl.captureWallMs > 0.0 && sl.dx12SubmitWallMs >= sl.captureWallMs) {
                                    pt.capture_to_proxy_submit_ms = sl.dx12SubmitWallMs - sl.captureWallMs;
                                }
                                if (sl.dx12SubmitWallMs > 0.0 && doneMs >= sl.dx12SubmitWallMs) {
                                    pt.proxy_wall_ms = doneMs - sl.dx12SubmitWallMs;
                                }
                                const double pg = lastProxyGpuMs.load(std::memory_order_relaxed);
                                pt.proxy_gpu_ms = (pg > 0.0) ? pg : -1.0;
                                pt.ion_lift_gpu_ms = 0.0;
                                if (pt.proxy_wall_ms >= 0.0) {
                                    pt.gpu_queue_wait_ms = std::max(0.0, pt.proxy_wall_ms - (pt.proxy_gpu_ms > 0.0 ? pt.proxy_gpu_ms : 0.0));
                                }
                                lastPickupTiming = pt;
                            }
                            (*cb)(proxyPtr);
                            lastPickupTiming = {};
                            dx12ObsReadingSlot.store(-1, std::memory_order_release);
                        } else if (dx12ObsWakeEvent) {
                            SetEvent(dx12ObsWakeEvent);
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lk(dx12ObsMu);
                        if (dx12ObsSeq == seenSeq) {
                            dx12ObsBusy = false;
                            dx12ObsActiveSlot.store(-1, std::memory_order_release);
                            dx12ObsActiveTicket.store(0, std::memory_order_release);
                            dx12ObsIdleCv.notify_all();
                        }
                    }
                }
            });
        }
        {
            std::lock_guard<std::mutex> lk(dx12ObsMu);
            // Step 2: Do not re-arm the DX12 observer for a ticket it is already waiting on.
            if (dxTicket > 0 && dx12ObsBusy && dx12ObsActiveTicket.load(std::memory_order_acquire) == dxTicket) {
                return;
            }
            if (dx12ObsWakeEvent) ResetEvent(dx12ObsWakeEvent);
            dx12ObsSlot = slotIdx;
            dx12ObsTicket = dxTicket;
            dx12ObsFrameSeq = frameSeq;
            dx12ObsReadyPtr = alreadyReadyPtr;
            dx12ObsPickup = std::move(pickup);
            dx12ObsDelivered = std::move(delivered);
            dx12ObsBusy = true;
            dx12ObsActiveSlot.store(slotIdx, std::memory_order_release);
            dx12ObsActiveTicket.store(dxTicket, std::memory_order_release);
            ++dx12ObsSeq;
        }
        dx12ObsCv.notify_one();
    }

    bool present(HANDLE wake, Pickup pickup, Select select, Pacing*, bool) override {
        if (!hasPendingDraw) return false;
        const int drawSlot = (pendingDrawSlot >= 0 && pendingDrawSlot < 3) ? pendingDrawSlot : curSlot;
        pollDx12SlotsNonBlocking(drawSlot);
        if (injectFault && injectFault(3)) {
            hasPendingDraw = false;
            pendingDrawSlot = -1;
            return false;
        }
        auto& s = slots[drawSlot];
        const double tPresEntry = nowMs();
        s.drawCaptureWallMs = (armedFrameCaptureWallMs > 0.0) ? armedFrameCaptureWallMs : s.captureWallMs;
        s.drawHasSourceToPickup = armedHasSourceToPickup;
        s.drawSourceToPickupMs = armedSourceToPickupMs;
        armedFrameCaptureWallMs = 0.0;
        armedHasSourceToPickup = false;
        armedSourceToPickupMs = 0.0;
        const double thisCapToEntryMs = (s.drawCaptureWallMs > 0.0) ? std::max(0.0, tPresEntry - s.drawCaptureWallMs) : 0.0;
        s.drawPresentQpc = 0;
        lastPresentWaits = {};
        double thisPresentWaitMs = 0.0;
        double thisInPresentWaitMs = 0.0;
        double thisDx12WaitMs = 0.0;
        double thisAcquireMs = 0.0;
        double thisSelectWaitMs = 0.0;
        auto abortPresent = [&]() -> bool {
            for (auto& lease : wgcLeases) {
                if (lease.slot == drawSlot) lease.drawSubmitted = true;
            }
            hasPendingDraw = false;
            pendingDrawSlot = -1;
            return false;
        };

        // r35 Step 2: Create pickup + delivered flag ONCE per present() call and arm the DX12
        // observer EARLY (before vkWaitForPresent2KHR) so Hexagon V81 picks up DX12-produced
        // inputs without waiting behind FIFO present pacing!
        std::shared_ptr<Pickup> sharedPickup;
        std::shared_ptr<std::atomic<bool>> delivered;
        if (wake) {
            sharedPickup = std::make_shared<Pickup>(std::move(pickup));
            delivered = std::make_shared<std::atomic<bool>>(false);
        }

        hexen::vk_input::ProducedSlot dx12Ps{};
        bool dx12Ready = false;
        bool dx12FaultTrippedHere = false;
        bool dx12ObserverArmedEarly = false;
        bool vkObserverArmedEarly = false;
        bool didPresentWait = false;
        bool skippedWaitFromBeforeCapture = false;
        if (s.dx12JobSubmitted) {
            if (s.drawUsesDx12Compact && s.dx12HostPtr) {
                dx12Ready = true;
                dx12Ps.host_rgba16f = s.dx12HostPtr;
            } else if (s.dx12InFlightTicket > 0 && inputProducer && !dx12DisabledFatal.load(std::memory_order_acquire)) {
                bool preReady = false;
                bool preErr = false;
                bool preFatal = false;
                try {
                    if (shouldInjectDx12Fault(hexen::vk_input::FaultInject::Timeout)) {
                        preErr = true;
                        dx12TimeoutsExtra.fetch_add(1, std::memory_order_relaxed);
                    } else if (shouldInjectDx12Fault(hexen::vk_input::FaultInject::DeviceLost)) {
                        throw hexen::vk_input::DeviceRemovedError("[vk-dx12-input] injected DX12 device_lost on early poll");
                    } else {
                        preReady = inputProducer->poll(drawSlot, s.dx12InFlightTicket, dx12Ps) &&
                                   dx12Ps.host_rgba16f != nullptr;
                    }
                } catch (const hexen::vk_input::DeviceRemovedError& e) {
                    std::fprintf(stderr, "[vk-apex] DX12 device removed on early poll (%s); disabling DX12 input\n", e.what());
                    preErr = true;
                    preFatal = true;
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "[vk-apex] DX12 input early poll fault (%s); falling back inline to Pure Vulkan\n", e.what());
                    preErr = true;
                    preFatal = false;
                }
                if (preReady) {
                    dx12Ready = true;
                    s.drawUsesDx12Compact = true;
                    s.dx12HostPtr = dx12Ps.host_rgba16f;
                    s.dx12InFlightTicket = 0;
                    if (dx12Ps.gpu_exec_ms > 0.0 && dx12Ps.gpu_exec_ms < 200.0) {
                        lastProxyGpuMs.store(dx12Ps.gpu_exec_ms, std::memory_order_relaxed);
                    }
                } else if (preErr) {
                    dx12FaultTrippedHere = true;
                    s.drawUsesDx12Compact = false;
                    s.dx12HostPtr = nullptr;
                    s.proxyRecorded = false;
                    tripDx12Cooldown(preFatal, s.dx12InFlightTicket);
                }
            }
            if (wake && !dx12FaultTrippedHere && !dx12DisabledFatal.load(std::memory_order_acquire)) {
                if (dx12Ready && s.dx12HostPtr) {
                    armDx12Observer(drawSlot, 0, s.frameSeq, s.dx12HostPtr, wake, sharedPickup, delivered);
                    dx12ObserverArmedEarly = true;
                } else if (s.dx12InFlightTicket > 0) {
                    armDx12Observer(drawSlot, s.dx12InFlightTicket, s.frameSeq, nullptr, wake, sharedPickup, delivered);
                    dx12ObserverArmedEarly = true;
                }
            }
        } else if (wake && s.proxyRecorded && s.proxyTicket > 0) {
            // r35 Step 3: Also arm Pure Vulkan early-proxy observer BEFORE vkWaitForPresent2KHR so
            // fallback !drawClock.valid() lastProxyServiceMs timing never includes FIFO present waits
            // (and Hexagon receives Pure Vulkan early proxies without waiting behind pacing!).
            armVkObserver(drawSlot, s.proxyTicket, s.frameSeq, s.ionToken, wake, sharedPickup, delivered,
                          /*afterPresentWait=*/false);
            vkObserverArmedEarly = true;
        }

        // Pace to previous REAL present if FIFO with depth > 0:
        //   depth=1 -> wait lastRealPresentId; depth=2 -> wait prevRealPresentId.
        // Optional Framewarp fills also increment presentId (required by VK_KHR_present_id),
        // so pacing against presentId - (depth - 1) would collapse depth=2 to depth=1 or block
        // a real frame on an optional fill at depth=1. Tracking real present IDs keeps depth
        // semantics exact whether fills are active or not.
        // r35 Step 5: If beforeCapture() ALREADY waited on this exact waitId, never wait again!
        if (activePresentMode != VK_PRESENT_MODE_FIFO_LATEST_READY_KHR && cfg.present_wait_depth > 0) {
#ifdef _WIN32
            if (dxgiWin.active) {
                if (dxgiWin.waitObj) {
                    if (dxgiWin.waitConsumedForFrame) {
                        ++paceBeforeCaptureSkippedInPresent;
                        skippedWaitFromBeforeCapture = true;
                        thisPresentWaitMs = lastBeforeCaptureWaitMs;
                        lastPresentWaits.present_wait_ms = thisPresentWaitMs;
                        lastBeforeCaptureWaitMs = 0.0;
                    } else {
                        bool didWait = false;
                        bool aborted = false;
                        waitDxgiLatencySliced(didWait, aborted, thisPresentWaitMs);
                        if (didWait) {
                            didPresentWait = true;
                            thisInPresentWaitMs = thisPresentWaitMs;
                            lastPresentWaits.present_wait_ms = thisPresentWaitMs;
                        }
                        if (aborted) return abortPresent();
                    }
                }
            } else
#endif
            {
            const uint64_t depth = uint64_t(cfg.present_wait_depth);
            const uint64_t waitId = (depth == 1u) ? lastRealPresentId : prevRealPresentId;
            if (waitId > 0u) {
                if (lastPacedWaitId >= waitId) {
                    ++paceBeforeCaptureSkippedInPresent;
                    skippedWaitFromBeforeCapture = true;
                    thisPresentWaitMs = lastBeforeCaptureWaitMs;
                    lastPresentWaits.present_wait_ms = thisPresentWaitMs;
                    lastBeforeCaptureWaitMs = 0.0;
                } else {
                    bool didWait = false;
                    bool aborted = false;
                    const VkResult wr = waitPresentIdSliced(waitId, depth, drawSlot,
                                                            didWait, aborted, thisPresentWaitMs);
                    if (didWait) {
                        didPresentWait = true;
                        thisInPresentWaitMs = thisPresentWaitMs;
                        lastPacedWaitId = waitId;
                        lastPresentWaits.present_wait_ms = thisPresentWaitMs;
                    }
                    if (wr == VK_ERROR_DEVICE_LOST) {
                        hasPendingDraw = false;
                        pendingDrawSlot = -1;
                        throw std::runtime_error("vkWaitForPresent failed (VK_ERROR_DEVICE_LOST)");
                    }
                    if (aborted || wr == VK_ERROR_OUT_OF_DATE_KHR || wr == VK_ERROR_SURFACE_LOST_KHR) {
                        return abortPresent();
                    }
                }
            }
            }
        }
        if (injectFault && injectFault(4)) {
            // Test-only early return after early observer arming & present wait (simulates OUT_OF_DATE/resize).
            return abortPresent();
        }

        // r34 Step 3 / r42 Step 4: At Async draw time, poll/wait boundedly on the DX12 job.
        // If ready, use it. If late, draw builds the input in Vulkan (includeProxy), leaves the
        // DX12 job running for the NPU, NEVER zeroes dx12InFlightTicket, and starts NO cooldown!
        auto runDx12DrawWait = [&](bool afterSelect) {
            if (!dx12Ready && !dx12FaultTrippedHere && s.dx12JobSubmitted && s.dx12HostPtr) {
                // completed(drawSlot) may have polled and retired s.dx12InFlightTicket during select().
                dx12Ready = true;
                s.drawUsesDx12Compact = true;
                dx12Ps.host_rgba16f = s.dx12HostPtr;
                return;
            }
            if (!dx12Ready && !dx12FaultTrippedHere && s.dx12JobSubmitted && s.dx12InFlightTicket > 0 && inputProducer) {
                bool waitOk = false;
                bool isError = false;
                bool fatalLoss = false;
                const double tdx0 = nowMs();
                const uint64_t effAsyncDrawWaitMs = dx12AsyncDrawWaitMs.load(std::memory_order_relaxed) +
                    (skippedWaitFromBeforeCapture ? cfg.dx12_pace_before_wait_bonus_ms : 0ull);
                const bool postWaitFlag = didPresentWait || (afterSelect && thisSelectWaitMs > 0.2);
                if (!dx12DisabledFatal.load(std::memory_order_acquire)) {
                    try {
                        if (shouldInjectDx12Fault(hexen::vk_input::FaultInject::Timeout)) {
                            waitOk = false;
                            isError = true;
                            dx12TimeoutsExtra.fetch_add(1, std::memory_order_relaxed);
                        } else if (shouldInjectDx12Fault(hexen::vk_input::FaultInject::DeviceLost)) {
                            throw hexen::vk_input::DeviceRemovedError("[vk-dx12-input] injected DX12 device_lost on draw poll");
                        } else if (effAsyncDrawWaitMs > 0) {
                            waitOk = inputProducer->wait(drawSlot, s.dx12InFlightTicket, effAsyncDrawWaitMs, dx12Ps,
                                                         /*count_timeout=*/false, /*after_present_wait=*/postWaitFlag) &&
                                     dx12Ps.host_rgba16f != nullptr;
                        } else {
                            waitOk = inputProducer->poll(drawSlot, s.dx12InFlightTicket, dx12Ps,
                                                         /*after_present_wait=*/postWaitFlag) &&
                                     dx12Ps.host_rgba16f != nullptr;
                        }
                    } catch (const hexen::vk_input::DeviceRemovedError& e) {
                        std::fprintf(stderr, "[vk-apex] DX12 device removed on draw poll (%s); disabling DX12 input\n", e.what());
                        waitOk = false;
                        isError = true;
                        fatalLoss = true;
                    } catch (const std::exception& e) {
                        std::fprintf(stderr, "[vk-apex] DX12 input poll fault (%s); falling back inline to Pure Vulkan\n", e.what());
                        waitOk = false;
                        isError = true;
                        fatalLoss = false;
                    }
                } else {
                    isError = true;
                }
                thisDx12WaitMs = std::max(0.0, nowMs() - tdx0);
                ++dx12WaitCalls;
                pushRingSample(dx12WaitSamples, dx12WaitWriteIdx, thisDx12WaitMs);
                if (thisDx12WaitMs > dx12WaitMaxMs) dx12WaitMaxMs = thisDx12WaitMs;
                if (thisDx12WaitMs > 5.0) ++dx12WaitOver5Ms;
                if (thisDx12WaitMs > 40.0) ++dx12WaitOver40Ms;
                lastPresentWaits.dx12_wait_ms = thisDx12WaitMs;
                if (waitOk) {
                    dx12Ready = true;
                    s.drawUsesDx12Compact = true;
                    if (dx12Ps.gpu_exec_ms > 0.0 && dx12Ps.gpu_exec_ms < 200.0) {
                        lastProxyGpuMs.store(dx12Ps.gpu_exec_ms, std::memory_order_relaxed);
                    }
                    s.dx12HostPtr = dx12Ps.host_rgba16f;
                    s.dx12InFlightTicket = 0;
                } else {
                    // Late DX12 job or fault: draw uses Vulkan includeProxy on s.compactImg.
                    // NEVER zero s.dx12InFlightTicket here so leases & slot reuse stay safe!
                    s.drawUsesDx12Compact = false;
                    s.dx12HostPtr = nullptr;
                    s.proxyRecorded = false;
                    if (isError) {
                        dx12FaultTrippedHere = true;
                        tripDx12Cooldown(fatalLoss, s.dx12InFlightTicket);
                    } else {
                        dx12LateDrawFallbacks.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        };

        // r42 Step 4: Overlap pure-CPU select() alignment with Adreno Node-1 DX12 compute proxy!
        // Running vkAcquireNextImageKHR + select() before dx12_wait executes ~2.4-5.6 ms of Oryon
        // CPU alignment in parallel with Node-1 compute instead of sleeping serially beforehand.
        if (!cfg.overlap_select_dx12_wait) {
            runDx12DrawWait(/*afterSelect=*/false);
        }

        uint32_t imgIdx = 0;
        const double tacq0 = nowMs();
        VkResult acq = VK_SUCCESS;
#ifdef _WIN32
        if (dxgiWin.active) {
            imgIdx = uint32_t(dxgiWin.sc3->GetCurrentBackBufferIndex());
        } else
#endif
        {
            acq = vkAcquireNextImageKHR(dev, swapchain, 250000000, s.imageAvail, VK_NULL_HANDLE, &imgIdx);
        }
        thisAcquireMs = std::max(0.0, nowMs() - tacq0);
        pushRingSample(presentAcquireSamples, presentAcquireWriteIdx, thisAcquireMs);
        if (thisAcquireMs > presentAcquireMaxMs) presentAcquireMaxMs = thisAcquireMs;
        if (thisAcquireMs > 5.0) ++presentAcquireOver5Ms;
        if (thisAcquireMs > 40.0) ++presentAcquireOver40Ms;
        lastPresentWaits.acquire_ms = thisAcquireMs;
        if (acq == VK_ERROR_DEVICE_LOST) {
            hasPendingDraw = false;
            pendingDrawSlot = -1;
            throw std::runtime_error("vkAcquireNextImageKHR failed (VK_ERROR_DEVICE_LOST)");
        }
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
            return abortPresent();
        }

        // Allow late selection of the freshest NPU correction right after WSI admission!
        if (select) {
            const double tsel0 = nowMs();
            select();
            thisSelectWaitMs = std::max(0.0, nowMs() - tsel0);
        }

        if (cfg.overlap_select_dx12_wait) {
            runDx12DrawWait(/*afterSelect=*/true);
        }

        // Direct Vulkan 1.4 Host Image Copy (vkCopyMemoryToImage) for tiled guide & edit (edit-only when resident guide!)
        s.uploadCpuMs = 0.0;
        bool hostGridsUpdated = false;
        bool dx12StepNeedUma = false;
        if (dx12Ready && s.drawUsesDx12Compact && dx12Ps.host_rgba16f) {
            const size_t compactBytes = size_t(compactW) * size_t(compactH) * 8u;
            const double tu0 = nowMs();
            ImageObj& dstCompact = s.compactHostImg.image ? s.compactHostImg : s.compactImg;
            if (caps.host_image_copy && cfg.use_host_image_copy) {
                uploadCompactHost(dstCompact, dx12Ps.host_rgba16f);
                hostGridsUpdated = true;
                const bool needUma = (flowStepsRunning() && !inlineFlowStepsActive()) ||
                                     (cfg.eval_flow_readback && pendingFlowReadbackSeq > 0ull);
                if (needUma && s.umaProxy.mapped) {
                    std::memcpy(s.umaProxy.mapped, dx12Ps.host_rgba16f, compactBytes);
                    if (flowStepsRunning() && !inlineFlowStepsActive()) {
                        flushHostWrites(s.umaProxy);
                        dx12StepNeedUma = true;
                    }
                }
            } else if (s.umaProxy.mapped) {
                std::memcpy(s.umaProxy.mapped, dx12Ps.host_rgba16f, compactBytes);
                flushHostWrites(s.umaProxy);
                s.compactNeedsCopyFromUma = true;
                dx12StepNeedUma = flowStepsRunning() && !inlineFlowStepsActive();
            }
            s.uploadCpuMs += nowMs() - tu0;
        }
        // r41 Step 2 (Candidate A): Bind or upload correction via 4-slot immutable CorrectionRing!
        // Reuses already-resident versions across draw slots with ZERO redundant uploads, and
        // strictly verifies GPU reader fence retirement before overwriting any ring slot.
        const uint64_t nextDrawSeq = drawSubmitCounter + 1u;
        s.pendingStageUpload = false;
        if (pendingEdit && pendingVersion > 0) {
            const uint64_t uploadBytes = uint64_t(gridBytes) * (pendingGuide ? 2ull : 1ull);
            const uint64_t doneSeq = refreshCompletedDrawSeq();
            int targetCorrSlot = -1;
            bool alreadyResident = false;
            if (pendingGuide == nullptr) {
                // Resident-guide Sync update: reuse the slot holding the resident guide image.
                targetCorrSlot = std::clamp(lastResidentGuideSlot, 0, 3);
                alreadyResident = (corrRing.find_resident(pendingVersion) == targetCorrSlot);
                if (!alreadyResident && corrRing.slot_state(size_t(targetCorrSlot)).last_reader_draw_seq > doneSeq) {
                    for (int i = 0; i < 3; ++i) {
                        if (slots[i].drawFence && slots[i].drawSubmitSeq >= corrRing.slot_state(size_t(targetCorrSlot)).last_reader_draw_seq) {
                            vkWaitForFences(dev, 1, &slots[i].drawFence, VK_TRUE, 500000000ull);
                        }
                    }
                    refreshCompletedDrawSeq();
                }
            } else {
                targetCorrSlot = corrRing.acquire_write_slot(pendingVersion, doneSeq, uploadBytes, alreadyResident);
                if (targetCorrSlot < 0) {
                    uint64_t oldestSeq = UINT64_MAX;
                    VkFence oldestFence = VK_NULL_HANDLE;
                    for (int i = 0; i < 3; ++i) {
                        if (slots[i].drawFence && slots[i].drawSubmitSeq > doneSeq && slots[i].drawSubmitSeq < oldestSeq) {
                            oldestSeq = slots[i].drawSubmitSeq;
                            oldestFence = slots[i].drawFence;
                        }
                    }
                    if (oldestFence) vkWaitForFences(dev, 1, &oldestFence, VK_TRUE, 500000000ull);
                    const uint64_t doneSeq2 = refreshCompletedDrawSeq();
                    targetCorrSlot = corrRing.acquire_write_slot(pendingVersion, doneSeq2, uploadBytes, alreadyResident);
                    if (targetCorrSlot < 0) targetCorrSlot = 0;
                }
            }
            s.activeCorrSlot = targetCorrSlot;
            if (alreadyResident) {
                if (direct) ++direct->gridReuse;
            } else {
                auto& dstCorr = corrRingImgs[targetCorrSlot];
                hexen::late_apex::CorrSlotMeta cmeta{};
                cmeta.corr_gen = pendingVersion;
                cmeta.source_capture_ms = armedDrawMeta.selected_corr_source_ms;
                cmeta.out_gidx = armedDrawMeta.out_gidx;
                cmeta.history_gen = armedDrawMeta.history_gen;
                cmeta.fovea_hash = armedDrawMeta.fovea_hash;
                cmeta.has_guide = (pendingGuide != nullptr) || corrRing.slot_state(size_t(targetCorrSlot)).meta.has_guide;
                if (caps.host_image_copy && cfg.use_host_image_copy) {
                    const double tu0 = nowMs();
                    if (pendingGuide) uploadGridHost(dstCorr.guideImg, pendingGuide);
                    uploadGridHost(dstCorr.editImg, pendingEdit);
                    s.uploadCpuMs += nowMs() - tu0;
                    s.uploadedVersion = pendingVersion;
                    hostGridsUpdated = true;
                    if (direct) { ++direct->gridWrites; direct->hostCopyMs += s.uploadCpuMs; }
                } else {
                    s.pendingStageUpload = true;
                }
                corrRing.commit_upload(targetCorrSlot, cmeta, uploadBytes);
                if (pendingGuide) lastResidentGuideSlot = targetCorrSlot;
            }
            corrRing.pin_slot(targetCorrSlot, nextDrawSeq);
        } else {
            corrRing.pin_slot(std::clamp(s.activeCorrSlot, 0, 3), nextDrawSeq);
        }

        const double ts0 = nowMs();
        vk_check(vkResetFences(dev, 1, &s.drawFence), "vkResetFences(slot)");
        vk_check(vkResetCommandBuffer(s.drawCmd, 0), "vkResetCommandBuffer(draw)");
        const bool includeProxy = !s.proxyRecorded;
        Frame df = pendingFrame;
        df.left = s.originX;
        df.top = s.originY;
        lastVerifyWasFill = false;
        recordDrawInto(s.drawCmd, drawSlot, s, swapImages[imgIdx], df, includeProxy, hostGridsUpdated);
        lastDrawnFrame = df;

        VkSemaphoreSubmitInfo waits[4]{};
        uint32_t wc = 0;
#ifdef _WIN32
        const bool isDxgiPresent = dxgiWin.active;
#else
        const bool isDxgiPresent = false;
#endif
        if (!isDxgiPresent) {
            waits[wc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, s.imageAvail, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        }
        if (includeProxy) {
            bool waitCap = true;
            if (cfg.skip_ready_sem) {
                if (s.usingDirectWgc) {
                    const uint64_t d3dDone = captureFenceD3D->GetCompletedValue();
                    if (d3dDone == UINT64_MAX) throw std::runtime_error("Capture D3D11 device lost");
                    if (d3dDone >= captureSeq) {
                        waitCap = false;
                        if (direct) ++direct->semSkipped;
                    }
                } else {
                    uint64_t doneVal = 0;
                    if (vkGetSemaphoreCounterValue(dev, captureSem, &doneVal) == VK_SUCCESS && doneVal >= captureSeq) {
                        waitCap = false;
                        if (direct) ++direct->semSkipped;
                    }
                }
            }
            if (waitCap) {
                waits[wc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, captureSem, captureSeq, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
            }
            const uint64_t prevProxySeq = proxySeq;
            if (hasDedicatedCompute && !lastProxyOnGfx && prevProxySeq > 0) {
                waits[wc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, proxyDoneSem, prevProxySeq,
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
            }
            ++proxySeq;
            s.proxyTicket = proxySeq;
            ++proxyPiggybackedCount;
            if (direct) ++direct->proxyPiggybacked;
        } else if (!s.drawUsesDx12Compact && s.proxyTicket > 0) {
            waits[wc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, proxyDoneSem, s.proxyTicket,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0};
        }
        // Step 5: draw waits for stepDoneSem ONLY when --flow-catchup is enabled AND flow catch-up ran (never needed for inline step)!
        if (!inlineFlowStepsActive() && flowCatchupRunning() && s.hasFlowTs && pendingFrame.pad[1] > 0 && recentStepCount > 0 && recentStepTickets[0] > 0) {
            uint64_t stepDoneVal = 0;
            const bool alreadyDone = (vkGetSemaphoreCounterValue(dev, stepDoneSem, &stepDoneVal) == VK_SUCCESS &&
                                      stepDoneVal >= recentStepTickets[0]);
            if (alreadyDone) {
                if (direct) ++direct->flowCatchupAlreadyReady;
            } else {
                waits[wc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, stepDoneSem, recentStepTickets[0],
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
                if (direct) ++direct->flowCatchupWaits;
            }
        }

        VkSemaphoreSubmitInfo sigs[3]{};
        uint32_t sc = 0;
#ifdef _WIN32
        uint64_t dxgiTicket = 0;
        if (dxgiWin.active) {
            dxgiTicket = ++dxgiWin.presentSeq;
            sigs[sc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, dxgiWin.presentSem, dxgiTicket,
                          VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        } else
#endif
        {
            sigs[sc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, swapImages[imgIdx].renderFinished, 0,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        }
        if (includeProxy) {
            sigs[sc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, proxyDoneSem, s.proxyTicket,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
        }
        const bool watchDrawDone = (cfg.draw_complete_watch || !drawClock.valid()) && drawDoneSem != VK_NULL_HANDLE;
        uint64_t drawTicket = 0;
        if (watchDrawDone) {
            drawTicket = ++drawSeq;
            sigs[sc++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, drawDoneSem, drawTicket,
                          VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        }

        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, s.drawCmd, 0};
        VkSubmitInfo2 subs[2]{};
        subs[0] = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        subs[0].waitSemaphoreInfoCount = wc; subs[0].pWaitSemaphoreInfos = waits;
        subs[0].commandBufferInfoCount = 1; subs[0].pCommandBufferInfos = &cbs;
        subs[0].signalSemaphoreInfoCount = sc; subs[0].pSignalSemaphoreInfos = sigs;

        bool runStepBatch = false;
        VkCommandBufferSubmitInfo stepCbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, s.stepGfxCmd, 0};
        VkSemaphoreSubmitInfo stepWait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, stepDoneSem, 0,
                                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
        VkSemaphoreSubmitInfo stepSig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, stepDoneSem, 0,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
        if ((includeProxy || dx12StepNeedUma) && flowStepsRunning() && !inlineFlowStepsActive()) {
            const uint64_t prevStepSeq = stepSeq;
            vk_check(vkResetCommandBuffer(s.stepGfxCmd, 0), "ResetCmd(step-single)");
            VkCommandBufferBeginInfo sbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vk_check(vkBeginCommandBuffer(s.stepGfxCmd, &sbi), "BeginCmd(step-single)");
            const uint32_t qStep = uint32_t(drawSlot) * kSlotQueries + 10u;
            if (queryPool && direct) vkCmdResetQueryPool(s.stepGfxCmd, queryPool, qStep, 2);
            const auto rec = flowStepsEngine.record_from_uma_buffer(
                s.stepGfxCmd, s.umaProxy.buf, compactW, grid1H,
                (queryPool && direct) ? queryPool : VK_NULL_HANDLE, qStep);
            vk_check(vkEndCommandBuffer(s.stepGfxCmd), "EndCmd(step-single)");
            ++stepSeq;
            s.stepTicket = stepSeq;
            s.stepRingSlot = rec.step_slot;
            s.stepTileCount = rec.tile_count;
            s.stepProduced = rec.produced_step;
            s.hasStepTs = (queryPool != VK_NULL_HANDLE && direct != nullptr && rec.produced_step);
            if (rec.produced_step) {
                pushRecentStep(rec.step_slot, s.stepTicket);
            }
            const bool waitPrevStep = hasDedicatedCompute && !lastStepOnGfx && prevStepSeq > 0;
            stepWait.value = prevStepSeq;
            stepSig.value = s.stepTicket;
            subs[1] = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            subs[1].waitSemaphoreInfoCount = waitPrevStep ? 1u : 0u;
            subs[1].pWaitSemaphoreInfos = waitPrevStep ? &stepWait : nullptr;
            subs[1].commandBufferInfoCount = 1; subs[1].pCommandBufferInfos = &stepCbs;
            subs[1].signalSemaphoreInfoCount = 1; subs[1].pSignalSemaphoreInfos = &stepSig;
            runStepBatch = true;
        }
        if (drawClock.valid() || caps.calibrated_timestamps) {
            refreshDrawClock(drawClockForceRefresh);
        }
        LARGE_INTEGER subQpc{};
        QueryPerformanceCounter(&subQpc);
        const double subWallMs = double(subQpc.QuadPart) * qpcMs;
        if (includeProxy) {
            s.proxySubmitHostTick = uint64_t(subQpc.QuadPart);
            s.proxySubmitWallMs = subWallMs;
            s.proxyWasPiggybacked = true;
        }
        s.drawSubmitHostTick = uint64_t(subQpc.QuadPart);
        s.drawSubmitWallMs = subWallMs;
        s.drawLaWaitMs = armedDrawLaWaitMs;
        armedDrawLaWaitMs = 0.0;
        s.drawSubmitSeq = ++drawSubmitCounter;
        s.drawWatchTicket = drawTicket;
        s.drawMeta = armedDrawMeta;
        if (s.drawMeta.draw_seq == 0) s.drawMeta.draw_seq = s.drawSubmitSeq;
        s.drawMeta.last4_s2g_ms = recentRetiredS2g;
        s.drawMeta.la_wait_ms = s.drawLaWaitMs;
        armedDrawMeta = {};
        const double tSubCall0 = nowMs();
        const double thisRecordCmdMs = std::max(0.0, tSubCall0 - ts0);
        vk_check(vkQueueSubmit2(gfxQueue, runStepBatch ? 2u : 1u, subs, s.drawFence), "vkQueueSubmit2(draw)");
        const double tSubCall1 = nowMs();
        const double thisSubmitOnlyMs = std::max(0.0, tSubCall1 - tSubCall0);
        if (includeProxy) lastProxyOnGfx = true;
        if (runStepBatch) lastStepOnGfx = true;
        s.submitCpuMs = tSubCall1 - ts0;
        if (s.drawCaptureWallMs > 0.0) {
            const double thisTotalC2sMs = std::max(0.0, subWallMs - s.drawCaptureWallMs);
            size_t i0 = c2sWriteIdx, i1 = c2sWriteIdx, i2 = c2sWriteIdx, i3 = c2sWriteIdx;
            size_t i4 = c2sWriteIdx, i5 = c2sWriteIdx, i6 = c2sWriteIdx, i7 = c2sWriteIdx, i8 = c2sWriteIdx;
            pushRingSample(c2sEntrySamples, i0, thisCapToEntryMs);
            pushRingSample(c2sPresWaitSamples, i1, thisInPresentWaitMs);
            pushRingSample(c2sDx12WaitSamples, i2, thisDx12WaitMs);
            pushRingSample(c2sAcquireSamples, i3, thisAcquireMs);
            pushRingSample(c2sSelectWaitSamples, i4, thisSelectWaitMs);
            pushRingSample(c2sUploadSamples, i5, s.uploadCpuMs);
            pushRingSample(c2sRecordSamples, i6, thisRecordCmdMs);
            pushRingSample(c2sSubmitOnlySamples, i7, thisSubmitOnlyMs);
            pushRingSample(c2sTotalSamples, i8, thisTotalC2sMs);
            ++c2sWriteIdx;
        }
        if (watchDrawDone && drawTicket > 0) {
            {
                std::lock_guard<std::mutex> lk(drawObsMu);
                drawObsQueue.push_back(DrawObsItem{drawTicket, subWallMs});
            }
            drawObsCv.notify_one();
        }
        for (auto& lease : wgcLeases) {
            if (lease.slot == drawSlot) {
                lease.drawSubmitted = true;
                if (s.proxyTicket > 0) lease.proxyTicket = s.proxyTicket;
                if (s.dx12InFlightTicket > 0) lease.dx12Ticket = s.dx12InFlightTicket;
            }
        }

        // r35 Step 2 post-submit observer arming (reusing the single sharedPickup/delivered pair!):
        //   - DX12 job was ALREADY armed early at top of present() -> NEVER re-arm it here!
        //   - If the DX12 job was late or faulted at draw time (so includeProxy produced s.proxyTicket),
        //     or if this is a Pure Vulkan frame, arm Vulkan obsThread with the SAME (sharedPickup, delivered)
        //     pair so whichever finishes first delivers exactly once!
        if (wake) {
            if (!dx12ObserverArmedEarly && dx12Ready && s.dx12HostPtr) {
                armDx12Observer(drawSlot, 0, s.frameSeq, s.dx12HostPtr, wake, sharedPickup, delivered);
            } else if (!vkObserverArmedEarly && s.proxyTicket > 0) {
                armVkObserver(drawSlot, s.proxyTicket, s.frameSeq, s.ionToken, wake, sharedPickup, delivered,
                              /*afterPresentWait=*/(!includeProxy && didPresentWait));
            }
        }

        ++presentId;
        prevRealPresentId = lastRealPresentId;
        lastRealPresentId = presentId;
#ifdef _WIN32
        if (dxgiWin.active) {
            const HRESULT whr = dxgiWin.presentQueue->Wait(dxgiWin.presentFence.Get(), dxgiTicket);
            if (FAILED(whr)) {
                hasPendingDraw = false;
                pendingDrawSlot = -1;
                throw std::runtime_error("DXGI presentQueue->Wait failed (device lost)");
            }
            {
                LARGE_INTEGER pq{};
                QueryPerformanceCounter(&pq);
                lastPresentStartQpc.store(pq.QuadPart, std::memory_order_relaxed);
                lastPresentStartWallMs.store(double(pq.QuadPart) * qpcMs, std::memory_order_relaxed);
                s.drawPresentQpc = pq.QuadPart;
            }
            const double tpc0 = nowMs();
            DXGI_PRESENT_PARAMETERS dpp{};
            const HRESULT phr = dxgiWin.sc3->Present1(1, 0, &dpp);
            pushRingSample(presentCallSamples, presentCallWriteIdx, nowMs() - tpc0);
            if (SUCCEEDED(phr)) {
                dxgiWin.waitConsumedForFrame = false;
            }
            prevDrawnSlot = lastDrawnSlot;
            lastDrawnSlot = drawSlot;
            ++realPresentsCompleted;
            hasPendingDraw = false;
            pendingDrawSlot = -1;
            if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
                throw std::runtime_error("DXGI Present1 failed (VK_ERROR_DEVICE_LOST)");
            }
            return SUCCEEDED(phr);
        }
#endif
        VkPresentId2KHR pid2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, nullptr, 1, &presentId};
        VkPresentIdKHR pid1{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &presentId};
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        if (caps.present_id2) pi.pNext = &pid2;
        else if (caps.present_id) pi.pNext = &pid1;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &swapImages[imgIdx].renderFinished;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain;
        pi.pImageIndices = &imgIdx;
        {
            LARGE_INTEGER pq{};
            QueryPerformanceCounter(&pq);
            lastPresentStartQpc.store(pq.QuadPart, std::memory_order_relaxed);
            lastPresentStartWallMs.store(double(pq.QuadPart) * qpcMs, std::memory_order_relaxed);
            s.drawPresentQpc = pq.QuadPart;
        }
        const double tpc0 = nowMs();
        VkResult pr = vkQueuePresentKHR(gfxQueue, &pi);
        pushRingSample(presentCallSamples, presentCallWriteIdx, nowMs() - tpc0);
        prevDrawnSlot = lastDrawnSlot;
        lastDrawnSlot = drawSlot;
        ++realPresentsCompleted;
        hasPendingDraw = false;
        pendingDrawSlot = -1;
        if (pr == VK_ERROR_DEVICE_LOST) {
            throw std::runtime_error("vkQueuePresentKHR failed (VK_ERROR_DEVICE_LOST)");
        }
        return pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR;
    }

    const void* checked_output() override {
        if (!verifyMode || !verifyReadback.mapped) return nullptr;
        const int checkSlot = (lastDrawnSlot >= 0 && lastDrawnSlot < 3) ? lastDrawnSlot : 0;
        VkFence wf = (lastVerifyWasFill && fillFence != VK_NULL_HANDLE) ? fillFence : slots[checkSlot].drawFence;
        vk_check(vkWaitForFences(dev, 1, &wf, VK_TRUE, 250000000), "vkWaitForFences(verify)");
        if (lastVerifyWasFill) harvestFillTimestamps();
        invalidateHostReads(verifyReadback);
        std::memcpy(verifyHostBuf.data(), verifyReadback.mapped, verifyHostBuf.size());
#ifdef _WIN32
        if (!cfg.hdr && dxgiWin.active && swapFmt == VK_FORMAT_R8G8B8A8_UNORM) {
            // Self-check compares against BGRA8 reference bytes; DXGI presenter uses RGBA8 to preserve UBWC.
            for (size_t i = 0; i + 3 < verifyHostBuf.size(); i += 4) {
                std::swap(verifyHostBuf[i + 0], verifyHostBuf[i + 2]);
            }
        }
#endif
        return verifyHostBuf.data();
    }

    const void* checked_box_grid() override {
        const int checkSlot = (lastDrawnSlot >= 0 && lastDrawnSlot < 3) ? lastDrawnSlot : 0;
        return completed(checkSlot);
    }

    std::array<uint64_t, 4> flow_stats() const override {
        if (!flowStatsBuf.mapped) return {0, 0, 0, 0};
        invalidateHostReads(flowStatsBuf);
        uint32_t raw[4]{};
        std::memcpy(raw, flowStatsBuf.mapped, sizeof(raw));
        return {uint64_t(raw[0]), uint64_t(raw[1]), uint64_t(raw[2]), uint64_t(raw[3])};
    }

    bool configure_ion_lift(const IonLiftSpec& spec) override {
        if (!dev || !caps.external_memory_host || !pGetMemoryHostPointerProperties || !ionLiftPipe) return false;
        if (!spec.lift_f16_1024b || !spec.noise_f16 || spec.slot_count < 1 || spec.slot_count > 3) return false;
        if (!spec.grid_w || !spec.grid_h || !spec.field_w || !spec.field_h || !spec.ion_bytes) return false;
        const size_t align = std::max<size_t>(size_t(caps.host_ptr_alignment), 4096u);
        if ((spec.ion_bytes % align) != 0) return false;
        for (int i = 0; i < spec.slot_count; ++i) {
            if (!spec.ion_ptrs[i] || (reinterpret_cast<uintptr_t>(spec.ion_ptrs[i]) % align) != 0) return false;
        }
        drain();
        clear_ion_lift();
        try {
            const VkDeviceSize noiseBytes = VkDeviceSize(spec.field_w) * VkDeviceSize(spec.field_h) * 3u * 2u;
            ionNoiseBuf = makeBuffer(noiseBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false);
            std::memcpy(ionNoiseBuf.mapped, spec.noise_f16, size_t(noiseBytes));
            flushHostWrites(ionNoiseBuf);
            ionWeightsBuf = makeBuffer(1024u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false);
            std::memcpy(ionWeightsBuf.mapped, spec.lift_f16_1024b, 1024u);
            flushHostWrites(ionWeightsBuf);
            for (int i = 0; i < spec.slot_count; ++i) {
                ionOutBufs[size_t(i)] = importExternalIonBuffer(
                    spec.ion_ptrs[i], VkDeviceSize(spec.ion_bytes), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            }
            ionSlotCount = spec.slot_count;
            ionBasePC = LiftPC{};
            ionBasePC.gridW = int(spec.grid_w);
            ionBasePC.gridH = int(spec.grid_h);
            ionBasePC.fieldW = int(spec.field_w);
            ionBasePC.fieldH = int(spec.field_h);
            ionBasePC.yOffset = int(spec.y_offset);
            ionBasePC.invScale = 1.0f / spec.in_scale;
            ionBasePC.inZp = spec.in_zp;
            ionLiftReady = true;
            std::fprintf(stderr,
                "[vk-apex] Zero-Copy GPU->Hexagon ION Lift ACTIVE: grid %ux%u (field %ux%u, %d slots x %.2f MiB, mt=%u vis=%d cached=%d coherent=%d mappedSame=%d)\n",
                spec.grid_w, spec.grid_h, spec.field_w, spec.field_h, spec.slot_count,
                double(spec.ion_bytes) / (1024.0 * 1024.0),
                ionOutBufs[0].memTypeIndex, int(ionOutBufs[0].hostVisible),
                int(ionOutBufs[0].hostCached), int(ionOutBufs[0].hostCoherent),
                int(ionOutBufs[0].vkMappedSamePtr));
            return true;
        } catch (const std::exception& ex) {
            std::fprintf(stderr, "[vk-apex] Zero-Copy ION Lift disabled (%s)\n", ex.what());
            clear_ion_lift();
            return false;
        }
    }

    void clear_ion_lift() override {
        if (dev) vkDeviceWaitIdle(dev);
        ionLiftReady = false;
        ionSlotCount = 0;
        armedIonSlot = -1;
        armedIonToken = {};
        for (auto& s : slots) {
            s.ionSlot = -1;
            s.ionToken = {};
        }
        for (auto& b : ionOutBufs) destroyBuffer(b);
        destroyBuffer(ionNoiseBuf);
        destroyBuffer(ionWeightsBuf);
    }

    bool ion_lift_active() const override { return ionLiftReady; }

    void set_foveation(const foveated::GpuWarp& w) override {
        if (w == foveaState) return;
        if (dev) vkDeviceWaitIdle(dev);
        foveaState = w;
        if (foveaUbo.mapped) {
            std::memcpy(foveaUbo.mapped, &foveaState, sizeof(foveaState));
            flushHostWrites(foveaUbo);
        }
    }

    IonMemoryInfo ion_memory_info() const override {
        IonMemoryInfo info{};
        info.ext_external_memory_host = caps.external_memory_host;
        info.required_alignment = std::max<uint64_t>(caps.host_ptr_alignment, 4096u);
        info.uma_mem_type_index = slots[0].umaProxy.memTypeIndex;
        info.uma_host_coherent = slots[0].umaProxy.hostCoherent;
        if (ionLiftReady && ionSlotCount > 0) {
            const auto& b = ionOutBufs[0];
            info.import_ok = (b.mem != VK_NULL_HANDLE);
            info.supported_mem_type_bits = b.supportedMemTypeBits;
            info.selected_mem_type_index = b.memTypeIndex;
            info.host_visible = b.hostVisible;
            info.host_cached = b.hostCached;
            info.host_coherent = b.hostCoherent;
            info.vk_mapped_same_ptr = b.vkMappedSamePtr;
            info.cache_maintenance_required = info.import_ok && b.hostVisible && !b.hostCoherent;
        }
        return info;
    }

    void arm_ion_slot(int ion_slot, float inv_wp, float style, float tone, float structure, bool custom_cond) override {
        if (!ionLiftReady || ion_slot < 0 || ion_slot >= ionSlotCount) {
            armedIonSlot = -1;
            armedIonToken = {};
            return;
        }
        armedIonSlot = ion_slot;
        armedIonToken = {};
        armedIonPC = ionBasePC;
        armedIonPC.invWp = inv_wp;
        armedIonPC.style = style;
        armedIonPC.tone = tone;
        armedIonPC.structure = structure;
        armedIonPC.customCond = custom_cond ? 1 : 0;
    }

    void arm_ion_token(hexen::vk_ion::SlotToken tok, float inv_wp, float style, float tone, float structure, bool custom_cond) override {
        if (!ionLiftReady || !tok.valid() || tok.slot >= ionSlotCount) {
            armedIonSlot = -1;
            armedIonToken = {};
            return;
        }
        arm_ion_slot(tok.slot, inv_wp, style, tone, structure, custom_cond);
        armedIonToken = tok;
    }

    int completed_ion_slot(int capture_slot) const override {
        if (capture_slot < 0) return pickedIonSlot.load(std::memory_order_acquire);
        if (capture_slot >= 3) return -1;
        return slots[capture_slot].ionSlot;
    }

    hexen::vk_ion::SlotToken completed_ion_token(int capture_slot) const override {
        if (capture_slot < 0) {
            return (pickedIonSlot.load(std::memory_order_acquire) >= 0) ? pickedIonToken : hexen::vk_ion::SlotToken{};
        }
        if (capture_slot >= 3) return {};
        return slots[capture_slot].ionToken;
    }

    double last_ion_lift_gpu_ms() const override {
        return lastIonLiftMs.load(std::memory_order_relaxed);
    }

    bool flow_steps_gpu_active() const override { return flowStepsRunning(); }
    bool flow_steps_inline_active() const override { return flowStepsActive && cfg.inline_gpu_flow_step && !verifyMode; }
    void set_inline_gpu_flow_step(bool enable) override {
        if (cfg.inline_gpu_flow_step == enable) return;
        cfg.inline_gpu_flow_step = enable;
        if (flowStepsActive) {
            flowStepsEngine.reset_history();
            recentStepCount = 0;
            for (int k = 0; k < 4; ++k) { recentStepSlots[k] = 0; recentStepTickets[k] = 0; }
        }
    }
    void set_flow_step_guided(bool enable) override { cfg.flow_step_guided = enable; }

    void set_flow_steps_suspended(bool suspend) override {
        if (!flowStepsActive || suspend == flowStepsSuspended) return;
        flowStepsSuspended = suspend;
        reset_flow_steps();
    }

    bool flow_steps_suspended() const override { return flowStepsActive && flowStepsSuspended; }

    GpuFlowStepView completed_flow_step(int capture_slot, uint64_t wait_ns = 5000000ull) const override {
        GpuFlowStepView v{};
        if (!flowStepsRunning() || capture_slot < 0 || capture_slot >= 3) return v;
        const auto& s = slots[capture_slot];
        if (!s.stepProduced) return v;
        if (s.stepInlineInDraw) {
            if (!s.drawFence) return v;
            if (vkGetFenceStatus(dev, s.drawFence) != VK_SUCCESS) {
                if (wait_ns == 0ull) return v;
                if (vkWaitForFences(dev, 1, &s.drawFence, VK_TRUE, wait_ns) != VK_SUCCESS) return v;
            }
        } else {
            if (!s.stepTicket) return v;
            uint64_t val = 0;
            if (vkGetSemaphoreCounterValue(dev, stepDoneSem, &val) != VK_SUCCESS) return v;
            if (val < s.stepTicket) {
                if (wait_ns == 0ull) return v;
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &stepDoneSem, &s.stepTicket};
                if (vkWaitSemaphores(dev, &wi, wait_ns) != VK_SUCCESS) return v;
            }
        }
        v.tiles = flowStepsEngine.read_tiles(s.stepRingSlot);
        v.tile_count = s.stepTileCount;
        v.width = flowStepsEngine.width();
        v.height = flowStepsEngine.height();
        v.valid = (v.tiles != nullptr && v.tile_count > 0);
        return v;
    }

    bool flow_catchup_available() const override {
        return flowCatchupRunning() ||
               (cfg.enable_flow_catchup && flowCatchupPipe != VK_NULL_HANDLE && cpuStepCount > 0);
    }

    bool isCpuStepSlotInFlight(int slot) const {
        const uint64_t bseq = cpuStepBoundDrawSeq[slot];
        if (bseq == 0u || !dev) return false;
        for (int i = 0; i < 3; ++i) {
            if (slots[i].drawSubmitSeq == bseq && slots[i].drawFence != VK_NULL_HANDLE) {
                if (vkGetFenceStatus(dev, slots[i].drawFence) != VK_SUCCESS) return true;
            }
        }
        return false;
    }

    void push_cpu_flow_step(const uint32_t* tiles, uint32_t tile_count, const CpuFlowStepMeta& meta) override {
        if (!dev || !tiles || tile_count == 0u || !cfg.enable_flow_catchup || flowCatchupPipe == VK_NULL_HANDLE) return;
        const uint32_t expected = ((grid2W + 7u) / 8u) * ((grid2H + 7u) / 8u);
        if (tile_count != expected) return;
        if (cpuStepTileCount != expected) {
            if (cpuStepTileCount != 0u) vkDeviceWaitIdle(dev);
            for (int i = 0; i < kCpuStepRing; ++i) {
                destroyBuffer(cpuStepBufs[i]);
                cpuStepMeta[i] = {};
                cpuStepBoundDrawSeq[i] = 0;
            }
            const VkDeviceSize bytes = VkDeviceSize(expected) * sizeof(uint32_t);
            for (int i = 0; i < kCpuStepRing; ++i) {
                cpuStepBufs[i] = makeBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false);
            }
            cpuStepTileCount = expected;
            cpuStepWriteIdx = 0;
            cpuStepCount = 0;
        }
        int slot = -1;
        for (int probe = 0; probe < kCpuStepRing; ++probe) {
            const int cand = int((cpuStepWriteIdx + uint32_t(probe)) % uint32_t(kCpuStepRing));
            if (cpuStepCount >= 1 && cand == cpuStepRecent[0]) continue; // never clobber the active newest slot
            if (!isCpuStepSlotInFlight(cand)) {
                slot = cand;
                cpuStepWriteIdx = uint32_t(cand + 1);
                break;
            }
        }
        if (slot < 0 || !cpuStepBufs[slot].mapped) {
            ++catchupRingWaitSkips;
            return;
        }
        std::memcpy(cpuStepBufs[slot].mapped, tiles, size_t(tile_count) * sizeof(uint32_t));
        flushHostWrites(cpuStepBufs[slot]);
        cpuStepMeta[slot] = meta;
        cpuStepBoundDrawSeq[slot] = 0;
        cpuStepRecent[1] = cpuStepRecent[0];
        cpuStepRecent[0] = slot;
        cpuStepCount = std::min(2, cpuStepCount + 1);
    }

    void set_cpu_align_times(double aligned_ms, double draw_ms) override {
        curCpuAlignedTimeMs = aligned_ms;
        curCpuDrawTimeMs = draw_ms;
    }

    FlowCatchupStats flow_catchup_stats() const override {
        FlowCatchupStats st{};
        st.steps_guessed = catchupStepsGuessed;
        st.steps_too_old = catchupStepsTooOld;
        st.ring_wait_skips = catchupRingWaitSkips;
        st.step_age_samples = catchupStepAgeSamples.size();
        samplePctPair(catchupStepAgeSamples, st.step_age_ms_p50, st.step_age_ms_p95);
        return st;
    }

    void clear_cpu_flow_steps() override {
        cpuStepCount = 0;
        cpuStepRecent[0] = cpuStepRecent[1] = 0;
    }

    void reset_flow_steps() override {
        if (flowStepsActive) flowStepsEngine.reset_history();
        for (auto& sl : slots) {
            sl.stepProduced = false;
            sl.stepInlineInDraw = false;
            sl.stepTicket = 0;
        }
        recentStepCount = 0;
        for (int k = 0; k < 4; ++k) { recentStepSlots[k] = 0; recentStepTickets[k] = 0; }
        clear_cpu_flow_steps();
    }

    void arm_flow_readback_next_draw(uint64_t seq) override {
        if (!cfg.eval_flow_readback || seq == 0ull) return;
        pendingFlowReadbackSeq = seq;
    }

    FlowReadbackView poll_flow_readback(uint64_t seq) override {
        FlowReadbackView v{};
        if (!cfg.eval_flow_readback || seq == 0ull || !dev) return v;
        for (int i = 0; i < 3; ++i) {
            auto& s = slots[i];
            if (!s.hasFlowReadback || s.flowReadbackSeq != seq) continue;
            if (s.drawFence && vkGetFenceStatus(dev, s.drawFence) != VK_SUCCESS) return v;
            v.seq = seq;
            v.valid = true;
            if (s.flowReadbackRan && s.flowReadback.mapped) {
                invalidateHostReads(s.flowReadback);
                v.rgba16f = static_cast<const uint16_t*>(s.flowReadback.mapped);
                v.flow_w = int(s.flowReadbackW ? s.flowReadbackW : flowW);
                v.flow_h = int(s.flowReadbackH ? s.flowReadbackH : flowH);
            }
            if (s.umaProxy.mapped) {
                invalidateHostReads(s.umaProxy);
                v.cur_rgba16f = static_cast<const uint16_t*>(s.umaProxy.mapped) +
                                size_t(grid1H) * size_t(compactW) * 4u;
                v.cur_w = int(grid2W);
                v.cur_h = int(grid2H);
                v.cur_pitch_u16 = int(compactW) * 4;
            }
            s.hasFlowReadback = false;
            s.flowReadbackSeq = 0ull;
            s.flowReadbackRan = false;
            return v;
        }
        return v;
    }

    LastPickupTiming last_pickup_timing() const override {
        return lastPickupTiming;
    }

    bool framewarp_active() const override {
        return cfg.enable_framewarp && warpPipe != VK_NULL_HANDLE && fillFence != VK_NULL_HANDLE && fillUbo.mapped != nullptr;
    }

    bool real_draw_done(int capture_slot) const override {
        const int idx = (capture_slot >= 0 && capture_slot < 3) ? capture_slot : curSlot;
        if (!dev || idx < 0 || idx >= 3 || !slots[idx].drawFence) return true;
        return vkGetFenceStatus(dev, slots[idx].drawFence) == VK_SUCCESS;
    }

    bool fill_draw_done() const override {
        if (!dev || !fillFence) return true;
        return vkGetFenceStatus(dev, fillFence) == VK_SUCCESS;
    }

    double last_real_draw_gpu_ms() const override {
        return lastRealGpuMs.load(std::memory_order_relaxed);
    }

    double last_fill_gpu_ms() const override {
        return lastFillGpuMs.load(std::memory_order_relaxed);
    }

    bool present_fill(const WarpFill& fill, double* out_fill_gpu_ms) override {
#ifdef _WIN32
        if (dxgiWin.active) return false;
#endif
        if (!framewarp_active() || curSlot < 0 || curSlot >= 3 || (fill.warp_mask & 0x8000u) == 0u) return false;
        auto& s = slots[curSlot];
        // Never overlap an unretired real frame or an unretired prior fill!
        if (vkGetFenceStatus(dev, s.drawFence) != VK_SUCCESS) return false;
        if (vkGetFenceStatus(dev, fillFence) != VK_SUCCESS) return false;
        harvestFillTimestamps();
        fillSlot = -1;

        // Short non-blocking/2 ms WSI acquire: optional fills never stall the real-frame thread!
        uint32_t imgIdx = 0;
        const uint64_t acqTimeoutNs = verifyMode ? 250000000ull : 2000000ull;
        VkResult acq = vkAcquireNextImageKHR(dev, swapchain, acqTimeoutNs, fillImageAvail, VK_NULL_HANDLE, &imgIdx);
        if (acq == VK_ERROR_DEVICE_LOST) {
            throw std::runtime_error("vkAcquireNextImageKHR(fill) failed (VK_ERROR_DEVICE_LOST)");
        }
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) return false;

        std::memcpy(fillUbo.mapped, &fill, sizeof(WarpFill));
        flushHostWrites(fillUbo);

        vk_check(vkResetFences(dev, 1, &fillFence), "vkResetFences(fill)");
        vk_check(vkResetCommandBuffer(fillCmd, 0), "vkResetCommandBuffer(fill)");

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk_check(vkBeginCommandBuffer(fillCmd, &bi), "vkBeginCommandBuffer(fill)");

        if (queryPool) {
            vkCmdResetQueryPool(fillCmd, queryPool, kFillQBase, 2u);
            vkCmdWriteTimestamp2(fillCmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, queryPool, kFillQBase);
        }

        // Ensure any image bound into warpPipe that was skipped on a passthrough frame is in GENERAL layout.
        {
            VkImageMemoryBarrier2 initBars[3]{};
            uint32_t ibc = 0;
            auto ensureGen = [&](ImageObj& im, VkAccessFlags2 access) {
                if (im.initialized || !im.image) return;
                initBars[ibc] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                initBars[ibc].srcStageMask = VK_PIPELINE_STAGE_2_NONE;
                initBars[ibc].dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                initBars[ibc].dstAccessMask = access;
                initBars[ibc].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                initBars[ibc].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                initBars[ibc].image = im.image;
                initBars[ibc].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                im.initialized = true;
                ++ibc;
            };
            auto& fillCorr = corrRingImgs[std::clamp(s.activeCorrSlot, 0, 3)];
            ensureGen(fillCorr.guideImg, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            ensureGen(fillCorr.editImg, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            ensureGen(s.flowImg, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            if (ibc > 0) {
                VkDependencyInfo idep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                idep.imageMemoryBarrierCount = ibc;
                idep.pImageMemoryBarriers = initBars;
                vkCmdPipelineBarrier2(fillCmd, &idep);
            }
        }

        auto& target = swapImages[imgIdx];
        VkImageMemoryBarrier2 scPre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        scPre.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.srcAccessMask = VK_ACCESS_2_NONE;
        scPre.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        scPre.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        scPre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        scPre.newLayout = caps.unified_image_layouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        scPre.image = target.image;
        scPre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        preDep.imageMemoryBarrierCount = 1; preDep.pImageMemoryBarriers = &scPre;
        vkCmdPipelineBarrier2(fillCmd, &preDep);

        VkRenderingAttachmentInfo colorAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        colorAtt.imageView = target.view;
        colorAtt.imageLayout = scPre.newLayout;
        colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {width, height}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &colorAtt;

        vkCmdBeginRendering(fillCmd, &ri);
        VkViewport vp{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {width, height}};
        vkCmdSetViewport(fillCmd, 0, 1, &vp);
        vkCmdSetScissor(fillCmd, 0, 1, &scissor);

        auto& fillCorrBind = corrRingImgs[std::clamp(s.activeCorrSlot, 0, 3)];
        VkDescriptorImageInfo dSrc{VK_NULL_HANDLE, s.activeSrcView ? s.activeSrcView : s.srcImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo dGui{VK_NULL_HANDLE, fillCorrBind.guideImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo dEdt{VK_NULL_HANDLE, fillCorrBind.editImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkImageView activeCmpView = (s.drawUsesDx12Compact && s.compactHostImg.view) ? s.compactHostImg.view : s.compactImg.view;
        VkDescriptorImageInfo dCmp{VK_NULL_HANDLE, activeCmpView, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo dFlw{VK_NULL_HANDLE, s.flowImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo dUbo{fillUbo.buf, 0, sizeof(WarpFill)};
        VkDescriptorBufferInfo dFov{foveaUbo.buf, 0, sizeof(foveated::GpuWarp)};
        VkWriteDescriptorSet dw[7]{
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dSrc, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dGui, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 2, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dEdt, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 3, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dCmp, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 4, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &dFlw, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 5, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &dUbo, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 6, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &dFov, nullptr},
        };
        Frame ff = lastDrawnFrame;
        ff.splitMode = 0; // Never draw split divider on fill frames.
        vkCmdBindPipeline(fillCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, warpPipe);
        vkCmdPushDescriptorSet(fillCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, warpPipeLayout, 0, 7, dw);
        vkCmdPushConstants(fillCmd, warpPipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Frame), &ff);
        vkCmdDraw(fillCmd, 3, 1, 0, 0);
        vkCmdEndRendering(fillCmd);

        if (verifyMode && verifyReadback.buf) {
            VkImageMemoryBarrier2 preRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            preRead.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            preRead.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            preRead.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            preRead.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            preRead.oldLayout = scPre.newLayout;
            preRead.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            preRead.image = target.image;
            preRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo rd{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            rd.imageMemoryBarrierCount = 1; rd.pImageMemoryBarriers = &preRead;
            vkCmdPipelineBarrier2(fillCmd, &rd);

            VkBufferImageCopy bic{};
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {width, height, 1};
            vkCmdCopyImageToBuffer(fillCmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, verifyReadback.buf, 1, &bic);

            VkImageMemoryBarrier2 postRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            postRead.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            postRead.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            postRead.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
            postRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            postRead.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            postRead.image = target.image;
            postRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            rd.pImageMemoryBarriers = &postRead;
            vkCmdPipelineBarrier2(fillCmd, &rd);
        } else {
            VkImageMemoryBarrier2 scPost{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            scPost.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            scPost.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            scPost.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
            scPost.oldLayout = scPre.newLayout;
            scPost.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            scPost.image = target.image;
            scPost.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            postDep.imageMemoryBarrierCount = 1; postDep.pImageMemoryBarriers = &scPost;
            vkCmdPipelineBarrier2(fillCmd, &postDep);
        }

        if (queryPool) {
            vkCmdWriteTimestamp2(fillCmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, queryPool, kFillQBase + 1u);
            hasFillTs = true;
        }
        vk_check(vkEndCommandBuffer(fillCmd), "vkEndCommandBuffer(fill)");

        VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, fillImageAvail, 0,
                                       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, fillCmd, 0};
        VkSemaphoreSubmitInfo sigInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, target.renderFinished, 0,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        sub.waitSemaphoreInfoCount = 1; sub.pWaitSemaphoreInfos = &waitInfo;
        sub.commandBufferInfoCount = 1; sub.pCommandBufferInfos = &cbs;
        sub.signalSemaphoreInfoCount = 1; sub.pSignalSemaphoreInfos = &sigInfo;
        fillSubmitSeq = ++drawSubmitCounter;
        corrRing.pin_slot(std::clamp(s.activeCorrSlot, 0, 3), fillSubmitSeq);
        vk_check(vkQueueSubmit2(gfxQueue, 1, &sub, fillFence), "vkQueueSubmit2(fill)");
        fillSlot = curSlot;
        lastVerifyWasFill = true;

        ++presentId;
        VkPresentId2KHR pid2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, nullptr, 1, &presentId};
        VkPresentIdKHR pid1{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &presentId};
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        if (caps.present_id2) pi.pNext = &pid2;
        else if (caps.present_id) pi.pNext = &pid1;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &target.renderFinished;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain;
        pi.pImageIndices = &imgIdx;
        {
            LARGE_INTEGER pq{};
            QueryPerformanceCounter(&pq);
            lastPresentStartQpc.store(pq.QuadPart, std::memory_order_relaxed);
            lastPresentStartWallMs.store(nowMs(), std::memory_order_relaxed);
        }
        VkResult pr = vkQueuePresentKHR(gfxQueue, &pi);
        if (pr == VK_ERROR_DEVICE_LOST) {
            throw std::runtime_error("vkQueuePresentKHR(fill) failed (VK_ERROR_DEVICE_LOST)");
        }
        if (verifyMode && pr == VK_SUCCESS) {
            vk_check(vkWaitForFences(dev, 1, &fillFence, VK_TRUE, 250000000), "vkWaitForFences(fill-verify)");
            harvestFillTimestamps();
            fillSlot = -1;
        }
        if (out_fill_gpu_ms) *out_fill_gpu_ms = lastFillGpuMs.load(std::memory_order_relaxed);
        return pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR;
    }

    void set_dynamic_single_submit(bool enable) override {
        if (!enable && compactInTileMem && !caps.qcom_tile_submit_boundary) {
            return; // Static Full-GMEM compactImg requires single-submit; never violate submit boundary!
        }
        dynamicSingleSubmit = enable;
    }

    bool dynamic_single_submit_active() const override { return dynamicSingleSubmit; }

    bool high_priority_active() const override { return caps.high_priority_active; }

    double last_proxy_service_ms() const override {
        return lastProxyServiceMs.load(std::memory_order_relaxed);
    }

    double last_proxy_gpu_ms() const override {
        return lastProxyGpuMs.load(std::memory_order_relaxed);
    }

    double last_draw_service_ms() const override {
        return lastDrawServiceMs.load(std::memory_order_relaxed);
    }

    double last_draw_queue_wait_ms() const override {
        return lastDrawQueueWaitMs.load(std::memory_order_relaxed);
    }

    double last_draw_total_slack_ms() const override {
        return lastDrawTotalSlackMs.load(std::memory_order_relaxed);
    }

    void set_next_draw_la_wait_ms(double wait_ms) override {
        armedDrawLaWaitMs = std::max(0.0, wait_ms);
    }

    size_t drain_draw_slack_samples(DrawSlackSample* out, size_t cap) override {
        std::lock_guard<std::mutex> lk(drawSlackMu);
        const size_t n = std::min(cap, retiredDrawSlackSamples.size());
        for (size_t i = 0; i < n; ++i) out[i] = retiredDrawSlackSamples[i];
        retiredDrawSlackSamples.clear();
        return n;
    }

    uint64_t submit_capture_marker() override {
        if (!dev || !gfxQueue || !captureMarkerSem || !captureMarkerEvent) return 0;
        const uint64_t seq = captureMarkerSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        ResetEvent(captureMarkerEvent);
        VkSemaphoreSubmitInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr,
                                  captureMarkerSem, seq, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0};
        VkSubmitInfo2 sub{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        sub.signalSemaphoreInfoCount = 1;
        sub.pSignalSemaphoreInfos = &sig;
        if (vkQueueSubmit2(gfxQueue, 1, &sub, VK_NULL_HANDLE) != VK_SUCCESS) return 0;
        {
            std::lock_guard<std::mutex> lk(markerObsMu);
            markerObsPendingSeq = seq;
        }
        markerObsCv.notify_one();
        return seq;
    }

    HANDLE capture_marker_event() const override {
        return captureMarkerEvent;
    }

    bool capture_marker_retired(uint64_t seq) const override {
        return seq > 0 && captureMarkerCompleted.load(std::memory_order_acquire) >= seq;
    }

    std::string queue_families_summary() const override { return queueFamiliesSummary; }
    std::string late_apex_caps_summary() const override { return lateApexCapsSummary; }
    void set_late_apex_shadow(hexen::late_apex::ShadowTracker* tracker) override { lateApexShadow = tracker; }
    void set_next_draw_meta(const hexen::late_apex::DrawMetaTag& meta) override { armedDrawMeta = meta; }
    hexen::late_apex::RingLedger corr_ring_ledger() const override { return corrRing.ledger(); }
    bool draw_timing_calibrated() const override {
        return drawClock.valid();
    }

    void poll_completed_timestamps() override {
        harvestCompletedSlotsNonBlocking();
    }

    const char* active_present_mode_name() const override {
#ifdef _WIN32
        if (dxgiWin.active) {
            if (cfg.present_wait_depth == 0) return "fifo";
            if (cfg.present_wait_depth == 1) return "fifo_wait1";
            return "fifo_wait2";
        }
#endif
        if (activePresentMode == VK_PRESENT_MODE_FIFO_LATEST_READY_KHR) return "fifo_latest";
        if (cfg.present_wait_depth == 0) return "fifo";
        const bool fenceFallback = !caps.present_wait2 && !caps.present_wait;
        if (fenceFallback) {
            return (cfg.present_wait_depth == 1) ? "fifo_fence1" : "fifo_fence2";
        }
        if (cfg.present_wait_depth == 1) return "fifo_wait1";
        return "fifo_wait2";
    }

    const char* win_presenter_name() const override {
#ifdef _WIN32
        if (dxgiWin.active) return "dxgi";
#endif
        return "vkswapchain";
    }

    PresentPacingStats present_pacing_stats() const override {
        PresentPacingStats ps{};
        ps.wait_calls = presentWaitCalls;
        ps.wait_timeouts = presentWaitTimeouts;
        ps.fence_fallback_waits = presentFenceFallbackWaits;
        ps.present_samples = uint64_t(presentCallSamples.size());
        ps.last_present_id = presentId;
        ps.last_real_present_id = lastRealPresentId;
        ps.last_wait_present_id = lastWaitPresentId;
        samplePctPair(presentWaitSamples, ps.wait_ms_p50, ps.wait_ms_p95);
        ps.wait_ms_max = presentWaitMaxMs;
        ps.wait_over_5ms = presentWaitOver5Ms;
        ps.wait_over_40ms = presentWaitOver40Ms;
        samplePctPair(presentAcquireSamples, ps.acquire_ms_p50, ps.acquire_ms_p95);
        ps.acquire_ms_max = presentAcquireMaxMs;
        ps.acquire_over_5ms = presentAcquireOver5Ms;
        ps.acquire_over_40ms = presentAcquireOver40Ms;
        ps.dx12_wait_calls = dx12WaitCalls;
        samplePctPair(dx12WaitSamples, ps.dx12_wait_ms_p50, ps.dx12_wait_ms_p95);
        ps.dx12_wait_ms_max = dx12WaitMaxMs;
        ps.dx12_wait_over_5ms = dx12WaitOver5Ms;
        ps.dx12_wait_over_40ms = dx12WaitOver40Ms;
        samplePctPair(presentCallSamples, ps.present_call_ms_p50, ps.present_call_ms_p95);
        ps.using_fence_fallback = (activePresentMode != VK_PRESENT_MODE_FIFO_LATEST_READY_KHR) &&
                                  (cfg.present_wait_depth > 0) &&
                                  !caps.present_wait2 && !caps.present_wait;
        ps.pace_before_capture = cfg.pace_before_capture;
        ps.pace_before_capture_waits = paceBeforeCaptureWaits;
        ps.pace_before_capture_skipped_in_present = paceBeforeCaptureSkippedInPresent;
        ps.draw_fence_waits = drawFenceWaits;
        ps.draw_fence_already_ready = drawFenceAlreadyReady;
        samplePctPair(drawFenceWaitSamples, ps.draw_fence_wait_ms_p50, ps.draw_fence_wait_ms_p95);
        ps.draw_late_depth1_triggers = drawLateDepth1.triggers();
        ps.draw_late_depth1_waits = drawLateDepth1Waits;
        ps.proxy_piggybacked = proxyPiggybackedCount;
        ps.proxy_early = proxyEarlyCount;
        return ps;
    }

    C2SBreakdownStats c2s_breakdown_stats() const override {
        C2SBreakdownStats out{};
        out.samples = uint64_t(c2sTotalSamples.size());
        out.cap_to_present_entry = summarizeC2S(c2sEntrySamples);
        out.present_wait = summarizeC2S(c2sPresWaitSamples);
        out.dx12_wait = summarizeC2S(c2sDx12WaitSamples);
        out.acquire = summarizeC2S(c2sAcquireSamples);
        out.select_wait = summarizeC2S(c2sSelectWaitSamples);
        out.upload_cpu = summarizeC2S(c2sUploadSamples);
        out.record_cmd = summarizeC2S(c2sRecordSamples);
        out.submit_cpu = summarizeC2S(c2sSubmitOnlySamples);
        out.total_c2s = summarizeC2S(c2sTotalSamples);
        return out;
    }

    uint64_t pace_before_capture_wait_count() const override {
        return paceBeforeCaptureWaits;
    }

    void seed_pacing_samples_for_test(size_t count) override {
        constexpr size_t kMax = 4096;
        const size_t n = std::min(count, kMax);
        presentWaitSamples.clear();
        presentAcquireSamples.clear();
        dx12WaitSamples.clear();
        presentCallSamples.clear();
        presentWaitSamples.reserve(n);
        presentAcquireSamples.reserve(n);
        dx12WaitSamples.reserve(n);
        presentCallSamples.reserve(n);
        uint32_t rng = 0x2468ACE1u;
        for (size_t i = 0; i < n; ++i) {
            auto nxt = [&](double scale) {
                rng = rng * 1664525u + 1013904223u;
                return double(rng & 0xFFFu) * (scale / 4095.0);
            };
            presentWaitSamples.push_back(nxt(25.0));
            presentAcquireSamples.push_back(nxt(2.0));
            dx12WaitSamples.push_back(nxt(4.0));
            presentCallSamples.push_back(nxt(1.5));
        }
        presentWaitWriteIdx = n;
        presentAcquireWriteIdx = n;
        dx12WaitWriteIdx = n;
        presentCallWriteIdx = n;
    }

    LastPresentWaitTimes last_present_wait_times() const override {
        return lastPresentWaits;
    }

    void set_frame_capture_wall_ms(double wall_ms, bool has_s2p = false, double s2p_ms = 0.0) override {
        armedFrameCaptureWallMs = wall_ms;
        armedHasSourceToPickup = has_s2p;
        armedSourceToPickupMs = has_s2p ? s2p_ms : 0.0;
    }

    std::vector<FrameStageSplitSample> frame_stage_split_samples() override {
        if (dev) {
            for (int i = 0; i < 3; ++i) {
                if (slots[i].hasTimestamps && slots[i].drawFence &&
                    vkGetFenceStatus(dev, slots[i].drawFence) == VK_SUCCESS) {
                    harvestTimestamps(i);
                }
            }
        }
        // Final patch pass for any host-watched completions that arrived right after harvestTimestamps().
        if (!frameStageTickets.empty()) {
            std::lock_guard<std::mutex> hlk(drawHostCompleteMu);
            const size_t n = std::min(frameStageSplit.size(), frameStageTickets.size());
            for (size_t i = 0; i < n; ++i) {
                if (frameStageSplit[i].submit_to_host_complete_ms < 0.0 && frameStageTickets[i] > 0) {
                    auto it = drawHostCompleteMap.find(frameStageTickets[i]);
                    if (it != drawHostCompleteMap.end()) {
                        frameStageSplit[i].submit_to_host_complete_ms = it->second;
                        frameStageSplit[i].draw_end_to_host_complete_ms =
                            it->second - (frameStageSplit[i].submit_to_gpu_start_ms +
                                          frameStageSplit[i].gpu_start_to_end_ms);
                    }
                }
            }
        }
        return frameStageSplit;
    }

    void set_pace_before_capture(bool enable) override {
        cfg.pace_before_capture = enable;
    }

    bool pace_before_capture_active() const override {
        return cfg.pace_before_capture;
    }

    bool draw_pace_active() const override {
        return cfg.draw_pace_mode != 0;
    }

    int64_t last_present_start_qpc() const override {
        return lastPresentStartQpc.load(std::memory_order_relaxed);
    }

    double last_present_start_wall_ms() const override {
        return lastPresentStartWallMs.load(std::memory_order_relaxed);
    }

    void set_dx12_input_active(bool enable) override {
        if (!inputProducer || dx12DisabledFatal.load(std::memory_order_acquire)) {
            dx12InputActive = false;
            return;
        }
        if (cfg.dx12_input_mode == hexen::vk_input::Mode::Off) {
            dx12InputActive = false;
            return;
        }
        if (cfg.dx12_input_mode == hexen::vk_input::Mode::On) {
            dx12InputActive = true;
            return;
        }
        if (enable != dx12InputActive) {
            if (enable) ++autoOnTransitions;
            else ++autoOffTransitions;
        }
        dx12InputActive = enable;
    }

    void set_dx12_async_draw_wait_ms(uint64_t wait_ms) override {
        dx12AsyncDrawWaitMs.store(std::min<uint64_t>(40ull, wait_ms), std::memory_order_relaxed);
    }

    uint64_t dx12_async_draw_wait_ms() const override {
        return dx12AsyncDrawWaitMs.load(std::memory_order_relaxed);
    }

    bool dx12_input_active() const override {
        return dx12InputActive && bool(inputProducer) &&
               !dx12DisabledFatal.load(std::memory_order_acquire) &&
               !isDx12InCooldown();
    }

    bool dx12_input_permanently_disabled() const override {
        return dx12DisabledFatal.load(std::memory_order_acquire);
    }

    hexen::vk_input::Stats dx12_input_fast_stats() const override {
        hexen::vk_input::Stats st = inputProducer ? inputProducer->fast_stats() : hexen::vk_input::Stats{};
        st.timeouts += dx12TimeoutsExtra.load(std::memory_order_relaxed);
        st.fallbacks += dx12Fallbacks.load(std::memory_order_relaxed);
        st.cooldown_skips += dx12CooldownSkips.load(std::memory_order_relaxed);
        st.late_draw_fallbacks += dx12LateDrawFallbacks.load(std::memory_order_relaxed);
        st.auto_on_transitions = autoOnTransitions;
        st.auto_off_transitions = autoOffTransitions;
        return st;
    }

    hexen::vk_input::Stats dx12_input_stats() const override {
        hexen::vk_input::Stats st = inputProducer ? inputProducer->stats() : hexen::vk_input::Stats{};
        st.timeouts += dx12TimeoutsExtra.load(std::memory_order_relaxed);
        st.fallbacks += dx12Fallbacks.load(std::memory_order_relaxed);
        st.cooldown_skips += dx12CooldownSkips.load(std::memory_order_relaxed);
        st.late_draw_fallbacks += dx12LateDrawFallbacks.load(std::memory_order_relaxed);
        st.auto_on_transitions = autoOnTransitions;
        st.auto_off_transitions = autoOffTransitions;
        return st;
    }
};

} // namespace

std::unique_ptr<AsyncVk> make_vulkan_apex(
    HWND hwnd, ID3D11Device* d3d11_device,
    int width, int height,
    int grid1_w, int grid1_h, int grid2_w, int grid2_h,
    const Config& cfg,
    bool verify, int lane,
    AsyncVk::Clocks* clocks,
    AsyncVk::DirectStats* direct,
    AsyncVk::Trial trial,
    Caps* out_caps) {
    return std::make_unique<ApexRenderer>(
        hwnd, d3d11_device, width, height, grid1_w, grid1_h, grid2_w, grid2_h,
        cfg, verify, lane, clocks, direct, trial, out_caps);
}

} // namespace hexen::vk_apex

#ifdef HEXEN_VK_APEX_STANDALONE_FACTORY
// Drop-in replacement for make_async_vk when building scripts/async_vulkan.py --apex.
std::unique_ptr<AsyncVk> make_async_vk(
    HWND hwnd, ID3D11Device* dev, int w, int h, int g1w, int g1h, int g2w, int g2h,
    bool, bool verify, int lane, bool, AsyncVk::Shadow, AsyncVk::ShadowStats&,
    AsyncVk::Clocks* clocks, bool, bool, AsyncVk::DirectStats* direct, AsyncVk::Trial trial) {
    hexen::vk_apex::Config cfg{};
    cfg.hdr = !trial.fieldLazy; // fieldLazy repurposed as SDR hint when passed via Apex wrapper
    cfg.use_qcom_box = true;
    cfg.foveate_area = trial.foveateArea;
    cfg.use_tile_memory = trial.vkTileMem;
    cfg.single_submit = trial.piggybackProxy;
    cfg.high_priority = trial.high;
    cfg.use_fifo_latest = (trial.vkPresentMode == 0);
    cfg.present_wait_depth = (trial.vkPresentMode == 1) ? 0 : (trial.vkPresentMode == 3 ? 1 : 2);
    cfg.pace_before_capture = trial.paceBeforeCapture;
    cfg.use_host_image_copy = true;
    cfg.skip_ready_sem = true;
    cfg.enable_flow_steps = trial.flowSteps || trial.vkFramewarp;
    cfg.enable_flow_catchup = trial.flowCatchup;
    cfg.base_tier = trial.vkBaseTier;
    cfg.disable_present_wait = trial.vkHidePresentWait;
    cfg.enable_framewarp = trial.vkFramewarp;
    cfg.dx12_input_mode = trial.dx12InputMode;
    cfg.dx12_readback = trial.dx12Readback;
    cfg.dx12_skip_capture_wait = trial.dx12SkipCaptureWait;
    cfg.dx12_fault_inject = trial.dx12FaultInject;
    cfg.dx12_fault_after_frames = trial.dx12FaultAfterFrames;
    cfg.dx12_async_draw_wait_ms = trial.dx12AsyncDrawWaitMs;
    cfg.dx12_pace_before_wait_bonus_ms = trial.dx12PaceBeforeWaitBonusMs;
    cfg.eval_flow_readback = trial.evalFlowReadback;
    cfg.catchup_time_scale = trial.catchupTimeScale;
    cfg.catchup_radius = trial.catchupRadius;
    cfg.catchup_scale_max = trial.catchupScaleMax;
    cfg.catchup_max_step_age_ms = trial.catchupMaxStepAgeMs;
    cfg.inline_gpu_flow_step = trial.inlineGpuFlowStep;
    cfg.flow_step_guided = trial.flowStepGuided;
    cfg.vk_flow_8x8 = trial.vkFlow8x8;
    cfg.draw_pace_mode = trial.vkDrawPaceMode;
    cfg.draw_complete_watch = trial.vkDrawCompleteWatch;
    cfg.overlap_select_dx12_wait = trial.vkOverlapSelectDx12;
    cfg.late_apex_marker = trial.vkLateApexMarker;
    cfg.win_presenter = (trial.vkWinPresenter == 1)
        ? hexen::vk_apex::WinPresenter::Dxgi
        : hexen::vk_apex::WinPresenter::VkSwapchain;
    return hexen::vk_apex::make_vulkan_apex(hwnd, dev, w, h, g1w, g1h, g2w, g2h, cfg, verify, lane, clocks, direct, trial);
}
#endif
