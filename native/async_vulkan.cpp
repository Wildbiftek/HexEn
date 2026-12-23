// Optional Async renderer. All resources and queue calls belong to the capture worker.
#define NOMINMAX
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include "async_vulkan.hpp"
#include <dxgi1_4.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include "hybrid_shader.hpp"
#include "vkProxyShared.hpp"
#ifdef HEXEN_VK_PRIME
#include "vkFlowCapture.hpp"
#include "vkFlowTiled.hpp"
#include "vkFragmentTiled.hpp"
#include "vkFragmentHistoryTiled.hpp"
#include "vkFragmentPairHistoryTiled.hpp"
#include "warpCamera.hpp"
#include "warpCapture.hpp"
#include "warpSeeds.hpp"
#include "warpField.hpp"
#include "warpAdaptive.hpp"
#include "boxProxy.hpp"
#include "warpFieldPrecheck.hpp"
#include "warpFieldAudit.hpp"
#include "warpFieldCheck.hpp"
#include "warpCompactCheck.hpp"
#include "warpFieldApproved.hpp"
#include "warpCubicApproved.hpp"
#include "warpCubicAudit.hpp"
#include "warpCubicCheck.hpp"
#include "warpCubicPrecheck.hpp"
#include "warpCapturePyramid.hpp"
#include "warpReduce.hpp"
#include "warpGuided.hpp"
#include "warpTraceSearch.hpp"
#include "warpTraceCoarse.hpp"
#include "warpTraceRecenter.hpp"
#include "vkFragmentCapture.hpp"
#include "vkFlowCaptureTiled.hpp"
#include "vkFragmentCaptureTiled.hpp"
#endif
#ifdef HEXEN_VK_FRAGMENT
#include "vs.hpp"
#include "vkFragment.hpp"
#include "vkFragmentShared.hpp"
#else
#include "vkResolveShared.hpp"
#include "vkResolve.hpp"
#endif
#include <wrl/client.h>
#include <vulkan/vulkan.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <stdexcept>
#include <vector>
#include <deque>
#include <condition_variable>
#include <thread>
#include <exception>
#include <cstdio>
#include <chrono>
#include <mutex>
#include <string>
#include "vkProxy.hpp"
#include "vkFlow.hpp"
#ifdef HEXEN_VK_PRIME
#include "shadowLuma.hpp"
#include "shadowMatch.hpp"
#include "shadowWindow.hpp"
#include "shadowLumaTile.hpp"
#include "shadowMatchTile.hpp"
#include <arm_neon.h>
#include "warpPyramid.hpp"
#include "warpCoarse.hpp"
#include "warpRecenter.hpp"
#include "warpWideAudit.hpp"
#include "warpGuide.hpp"
#include "warpSearch.hpp"
#include "warpSearchPatch.hpp"
#include "warpOutput.hpp"
#include "warpPrecheck.hpp"
#include "warpPrecheckAudit.hpp"
#include "warpOutputAudit.hpp"
#include "warpApproved.hpp"
#include "warpCheck.hpp"
#endif

namespace {
using Microsoft::WRL::ComPtr;
void check(VkResult r,const char* step) {
    if(r!=VK_SUCCESS) throw std::runtime_error(std::string(step)+" VkResult "+std::to_string(r));
}
void hr(HRESULT result,const char* what) {
    if(FAILED(result)) throw std::runtime_error(std::string(what)+" HRESULT "+std::to_string(result));
}
#define VK_INSTANCE_LIST(X) X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties2) X(GetPhysicalDeviceFeatures2) X(EnumerateDeviceExtensionProperties) \
 X(GetPhysicalDeviceFormatProperties) X(GetPhysicalDeviceFormatProperties2) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
 X(GetPhysicalDeviceSurfaceSupportKHR) X(GetPhysicalDeviceSurfaceFormatsKHR) X(GetPhysicalDeviceSurfacePresentModesKHR) X(GetPhysicalDeviceMemoryProperties) \
 X(CreateWin32SurfaceKHR) X(DestroySurfaceKHR) X(CreateDevice) X(GetDeviceProcAddr) X(GetPhysicalDeviceImageFormatProperties2) X(GetPhysicalDeviceExternalSemaphoreProperties)
#define VK_DEVICE_LIST(X) X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(CreateSwapchainKHR) \
 X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) X(CreateImageView) X(DestroyImageView) \
 X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdBeginQuery) X(CmdEndQuery) X(CmdResetQueryPool) X(CmdWriteTimestamp) X(CreateSemaphore) X(DestroySemaphore) X(CreateFence) X(DestroyFence) X(GetFenceStatus) X(ResetFences) \
 X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) \
 X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdCopyImage) X(CreateDescriptorPool) X(DestroyDescriptorPool) \
 X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
 X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateShaderModule) X(DestroyShaderModule) \
 X(CreateGraphicsPipelines) X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CmdBeginRenderPass) X(CmdDraw) X(CmdEndRenderPass) X(CreateComputePipelines) X(DestroyPipeline) X(CreateSampler) X(DestroySampler) X(CreateBufferView) X(DestroyBufferView) X(CreateBuffer) X(GetBufferMemoryRequirements) X(GetBufferMemoryRequirements2) X(DestroyBuffer) \
 X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CmdPipelineBarrier) \
 X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdDispatch) X(CmdDispatchIndirect) X(CmdPushConstants) X(AcquireNextImageKHR) \
 X(ImportSemaphoreWin32HandleKHR) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(GetMemoryWin32HandlePropertiesKHR) X(BindImageMemory) X(QueueSubmit) X(QueuePresentKHR) X(WaitForPresentKHR) X(WaitForFences) X(WaitSemaphores) X(CmdCopyImageToBuffer) X(CmdCopyBufferToImage)

#include "async_dx_proxy.hpp"
struct Renderer final : AsyncVk {
    DxProxy dxProxy;
#define DECL(fn) PFN_vk##fn vk##fn{};
    VK_INSTANCE_LIST(DECL)
    VK_DEVICE_LIST(DECL)
#undef DECL
    HMODULE dll{};
    VkInstance instance{};
    VkSurfaceKHR surface{};
    VkDevice dev{};
    VkQueue queue{},inputQueue{},secondQueue{};
    int previousLane=-1;
    Clocks* clocks=nullptr;
    VkQueryPool queryPool{},elapsedPool{};
    PFN_vkCopyMemoryToImage hostUpload{};
    PFN_vkTransitionImageLayout hostTransition{};
    Grids scratch{};
    PFN_vkGetCalibratedTimestampsKHR calibrate{};
    struct Sample {
        uint64_t device=0,cpu=0,deviation=0,id=0;
        double proxy=0,resolve=0;
    } samples[3];
    uint64_t proxyMask=0,drawMask=0;
    double tickMs=0,qpcMs=0;
    double submitTime() const {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return double(t.QuadPart)*qpcMs;
    }
    // Diagnostic only. The existing producer timeline is also the Vulkan
    // capture wait. A host wake is an upper bound, never a GPU timestamp.
    struct Probe { uint64_t id; double signal, pending, ready; };
    double signalTime=0;
    std::mutex probeLock;
    std::condition_variable probeWake;
    std::deque<Probe> probes;
    bool probeStop=false;
    std::thread probeThread;
    void observeFence() {
        for(;;) {
            Probe x{};
            {
                std::unique_lock<std::mutex> guard(probeLock);
                probeWake.wait(guard,[&]{return probeStop || !probes.empty();});
                if(probes.empty()) return;
                x=probes.front();
                probes.pop_front();
            }
            const bool before=x.ready>0;
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,nullptr,0,1,&captureSem,&x.id};
            while(!x.ready) {
                auto at=submitTime();
                if(at-x.signal>1000) return; // report refuses incomplete joins
                auto status=vkWaitSemaphores(dev,&wi,1000000);
                if(status==VK_SUCCESS) x.ready=submitTime();
                else if(status==VK_TIMEOUT) x.pending=at;
                else return;
            }
            direct->fence.push_back({double(x.id),x.signal,x.pending,x.ready,double(before)});
        }
    }
    // Only after the existing slot fence or device idle. No query wait,
    // queue flush, extra frame ownership or timestamp-based pacing.
    void collectTimes(int slot) {
        auto& s=samples[slot];
        if(!s.id) return;
        uint64_t ticks[4]{};
        auto status=vkGetQueryPoolResults(dev,queryPool,slot*4,4,sizeof(ticks),ticks,
                                         sizeof(uint64_t),VK_QUERY_RESULT_64_BIT);
        if(status==VK_SUCCESS && clocks->size()<90000) {
            std::array<double,8> row{double(s.id),s.proxy,s.resolve,double(s.deviation)/1e6};
            for(int i=0;i<4;i++)
                row[4+i]=double(s.cpu)*qpcMs+double((ticks[i]-s.device)&(i<2?proxyMask:drawMask))*tickMs;
            clocks->push_back(row);
            if(elapsedPool) {
                uint64_t elapsed=0;
                if(vkGetQueryPoolResults(dev,elapsedPool,slot,1,sizeof(elapsed),&elapsed,
                                         sizeof(elapsed),VK_QUERY_RESULT_64_BIT)==VK_SUCCESS)
                    direct->elapsedDraw.push_back({double(s.id),double(elapsed)*tickMs});
            }
        }
        s.id=0;
    }
    void startTimes(VkCommandBuffer cmd) {
        VkCalibratedTimestampInfoKHR domains[]={
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,nullptr,VK_TIME_DOMAIN_DEVICE_KHR},
            {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,nullptr,VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR}};
        auto& s=samples[index];
        uint64_t ticks[2]{};
        check(calibrate(dev,2,domains,ticks,&s.deviation),"calibrate GPU clock");
        s.device=ticks[0]; s.cpu=ticks[1];
        vkCmdResetQueryPool(cmd,queryPool,index*4,2);
        vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,queryPool,index*4);
    }
    int lane=0;
    Shadow shadow=Off;
    ShadowStats* motionStats=nullptr;
    bool hpm=false;
    PFN_vkCmdBindTileMemoryQCOM bindTile{};
    uint32_t inputFamily=0;
    VkSwapchainKHR chain{};
    VkCommandPool pool{},inputPool{};
    VkPipelineLayout layout{};
    VkSampler boxSampler{};
    VkDescriptorSetLayout setLayout{};
    VkDescriptorPool descriptors{};
    VkPipeline proxy{}, flow{}, resolve{};
    VkPhysicalDeviceMemoryProperties memory{};
    struct Buffer { VkBufferView view{}; VkBuffer handle{}; VkDeviceMemory mem{}; void* mapped{}; };
    struct SharedImage {
        ComPtr<ID3D12Resource> texture;
        ComPtr<ID3D11Texture2D> input;
        VkImage image{};
        VkImageView view{};
        VkDeviceMemory external{};
    };
    struct Slot : SharedImage {
        VkCommandBuffer cmd{},post{},graphicsProxy{};
        uint64_t proxyId=0;
#ifdef HEXEN_VK_PRIME
        uint64_t warpOrdinal=0;
        int warpStride=0,warpOffset=0,warpWidth=0,warpHeight=0;
#endif
        VkFence fence{};
        VkSemaphore available{};
        VkDescriptorSet set{},proxySet{};
        // The draw owns a pair until this slot's retirement fence signals.
        int pair=-1;
        SharedImage tiles[2];
        bool initialized=false;
        Buffer data[5]{};
        SharedImage grid;
        VkImage borrowed{};
        ComPtr<ID3D12Resource> dxSource;
        void* dxData=nullptr;
        int left=0,top=0;
        ComPtr<ID3D11RenderTargetView> target;
        ComPtr<ID3D11Texture2D> readback;
        std::vector<unsigned char> pixels;
        std::atomic<uint64_t> readable{0};
        uint64_t version=0;
    } slots[3];
    struct Image {
        VkImage image{}; VkImageView view{}; VkSemaphore ready{}; VkFramebuffer framebuffer{};
        VkFramebuffer withHistory[3]{};
    };
    std::vector<Image> outputs;
    uint32_t width{},height{},gridBytes{};
    int index=-1;
    Frame params{};
    uint64_t presentId=0;
    uint64_t displayId=0; // Extra WSI presents never advance real capture or proxy timelines.
#ifdef HEXEN_VK_AHEAD
    static constexpr uint64_t depth=2;
#else
    static constexpr uint64_t depth=1;
#endif
    // Aggregate only, never wait for instrumentation. Includes startup.
    struct Stage {
        double total=0,max=0;
        uint64_t count=0,slow=0;
        using Clock=std::chrono::steady_clock;
        void lap(Clock::time_point& start) {
            auto end=Clock::now();
            double ms=std::chrono::duration<double,std::milli>(end-start).count();
            start=end; total+=ms; max=std::max(max,ms); ++count; slow+=ms>=8;
        }
        void report(const char* name,uint64_t actualDepth) const {
            if(count) std::fprintf(stderr,"[vk-stage] depth=%u %s count=%llu mean_ms=%.3f max_ms=%.3f over8_ms=%llu\n",
                                   unsigned(actualDepth),name,(unsigned long long)count,total/count,max,(unsigned long long)slow);
        }
    } pacing,acquisition,submission,presentation;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Multithread> protection;
    bool restoreProtection=false;
    uint32_t compactWidth=0,compactHeight=0;
    ComPtr<ID3D11Texture2D> staging;

    static constexpr auto kind=VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    static constexpr auto fenceKind=VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    struct Nt {
        HANDLE value{};
        ~Nt(){ if(value) CloseHandle(value); }
    };
    ComPtr<ID3D11DeviceContext4> ctx4;
    ComPtr<ID3D11Fence> captured;
    // Wait on the exact Vulkan timeline that makes the coherent proxy readable.
    // A D3D notification can arrive before a zero-time Vulkan wait succeeds.
    std::mutex lock;
    std::condition_variable cv;
    std::thread observer;
    Nt proxyEvent;
    uint64_t requested=0;
    std::atomic<uint64_t> observed{0};
    bool quitting=false;
    uint64_t expired=0, superseded=0;
    // At most one waiting request and one leased slot. Capture may
    // supersede an unclaimed ticket but never writes to a leased slot.
    int requestedSlot=-1, reading=-1;
    uint64_t ticket[3]{};
    Pickup request;
    std::exception_ptr observerError;
    // The capture fence covers the staging copy. Only the observer maps it.
    // The ticket/lease protects reuse, and the release store publishes a
    // contiguous CPU snapshot for poll() without sharing a mapped pointer.
    void* readCaptured(Slot& s,uint64_t id) {
        if(s.dxData) {
            s.readable.store(id,std::memory_order_release);
            return s.dxData;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        hr(context->Map(s.readback.Get(),0,D3D11_MAP_READ,0,&m),"capture proxy map");
        size_t pitch=compactWidth*8;
        for(uint32_t y=0;y<compactHeight;++y)
            memcpy(s.pixels.data()+y*pitch,static_cast<const BYTE*>(m.pData)+y*m.RowPitch,pitch);
        context->Unmap(s.readback.Get(),0);
        s.readable.store(id,std::memory_order_release);
        return s.pixels.data();
    }
    void notify(HANDLE wake,uint64_t id,Pickup pickup) {
        if(!observer.joinable()) {
            if(!DuplicateHandle(GetCurrentProcess(),wake,GetCurrentProcess(),&proxyEvent.value,
                                EVENT_MODIFY_STATE,FALSE,0))
                throw std::runtime_error("Vulkan proxy event");
            observer=std::thread([this]{
                uint64_t pending=0;
                try {
                    for(;;) {
                        int slot;
                        Pickup deliver;
                        {
                            std::unique_lock<std::mutex> guard(lock);
                            cv.wait(guard,[&]{return quitting || requested>pending;});
                            if(quitting) return;
                            pending=requested;
                            slot=requestedSlot;
                            deliver=std::move(request);
                        }
                        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,nullptr,0,1,captureProxy?&captureSem:&finishSem,&pending};
                        auto status=trial.dxWake ? dxProxy.wait(pending) : vkWaitSemaphores(dev,&wi,250000000);
                        // A late compact input can be dropped. The final image
                        // fence still owns the slot and guards all future writes.
                        if(status==VK_TIMEOUT) { ++expired; continue; }
                        check(status,"proxy observer wait");
                        observed.store(pending,std::memory_order_release);
                        if(coalesceReady && deliver) {
                            // A later ready ticket would overwrite this mailbox
                            // entry. Avoid unpacking and copying it in the first
                            // place. No driver calls under the slot lock.
                            uint64_t next=0;
                            {
                                std::lock_guard<std::mutex> guard(lock);
                                if(request && ticket[requestedSlot]==requested) next=requested;
                            }
                            if(next>pending) {
                                wi.pValues=&next;
                                const auto ready=vkWaitSemaphores(dev,&wi,0);
                                if(ready==VK_SUCCESS) { ++superseded; continue; }
                                if(ready!=VK_TIMEOUT) check(ready,"newer proxy readiness");
                            }
                        }
                        {
                            std::lock_guard<std::mutex> guard(lock);
                            if(quitting) return;
                            if(!deliver) {
                                if(requested==pending) SetEvent(proxyEvent.value);
                                continue;
                            }
                            if(ticket[slot]!=pending) continue;
                            reading=slot;
                        }
                        // No Vulkan queue calls or player locks under the slot lock.
                        deliver(captureProxy ? readCaptured(slots[slot],pending) : slots[slot].data[3].mapped);
                        std::lock_guard<std::mutex> guard(lock);
                        reading=-1;
                    }
                } catch(...) {
                    std::lock_guard<std::mutex> guard(lock);
                    reading=-1;
                    observerError=std::current_exception();
                }
            });
        }
        {
            std::lock_guard<std::mutex> guard(lock);
            // WGC can win the wait while the previous event stays signalled.
            // Clear that hint before arming the new ID. Event publication uses
            // the same lock so a late signal cannot consume the next wait.
            if(!ResetEvent(proxyEvent.value)) throw std::runtime_error("Reset proxy event");
            requestedSlot=index;
            ticket[index]=id;
            request=std::move(pickup);
            requested=id;
        }
        cv.notify_one();
    }
    VkSemaphore captureSem{},finishSem{};
    uint64_t sequence=0;
    bool shared=false;
    Buffer verification{};
    void timeline(ID3D11Device5* device,ID3D11Fence** fence,VkSemaphore& sem) {
        hr(device->CreateFence(0,D3D11_FENCE_FLAG_SHARED,IID_PPV_ARGS(fence)),"create shared fence");
        Nt handle;
        hr((*fence)->CreateSharedHandle(nullptr,GENERIC_ALL,nullptr,&handle.value),"share fence");
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,nullptr,VK_SEMAPHORE_TYPE_TIMELINE,0};
        VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,&type};
        check(vkCreateSemaphore(dev,&ci,nullptr,&sem),"timeline");
        VkImportSemaphoreWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
        imp.semaphore=sem; imp.handleType=fenceKind; imp.handle=handle.value;
        check(vkImportSemaphoreWin32HandleKHR(dev,&imp),"import D3D fence");
    }
    static constexpr auto wgcKind=VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    // DXGI permits one CreateSharedHandle per resource. The resource owns
    // this token via private data. The token never owns the D3D texture.
    struct Export final : IUnknown {
        std::atomic<ULONG> refs{1};
        Nt handle;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void** out) override {
            if(!out) return E_POINTER;
            *out=nullptr;
            if(!IsEqualIID(iid,__uuidof(IUnknown))) return E_NOINTERFACE;
            *out=static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override {return ++refs;}
        ULONG STDMETHODCALLTYPE Release() override {
            auto count=--refs;
            if(!count) delete this;
            return count;
        }
    };
    struct Import : SharedImage { ComPtr<Export> token; };
    std::array<Import,4> poolImages{};
    struct Lease {
        int slot;
        std::function<void()> close;
    };
    std::deque<Lease> leases;
    unsigned credits=0;
    void hold(std::function<void()> release,unsigned poolSize) override {
        if(!direct || !release || poolSize<2 || poolSize>3 || index<0)
            throw std::runtime_error("Invalid Vulkan WGC lease");
        credits=poolSize-1;
        leases.push_back({index,std::move(release)});
        direct->peak=std::max(direct->peak,uint64_t(leases.size()));
    }
    void releaseOldest() {
        leases.front().close();
        leases.pop_front();
        ++direct->released;
    }
    void retireLeases(bool all) {
        while(!leases.empty()) {
            auto fence=slots[leases.front().slot].fence;
            auto status=vkGetFenceStatus(dev,fence);
            if(status==VK_NOT_READY) {
                // Keep one pool credit free for the next FrameArrived event.
                if(!all && leases.size()<=credits) break;
                auto start=Stage::Clock::now();
                status=vkWaitForFences(dev,1,&fence,VK_TRUE,250000000);
                direct->waitMs+=std::chrono::duration<double,std::milli>(Stage::Clock::now()-start).count();
                ++direct->waits;
            }
            check(status,"WGC retirement");
            releaseOldest();
        }
    }
    void drain() override {retireLeases(true);}
    void destroyImage(SharedImage& image) {
        if(image.view) vkDestroyImageView(dev,image.view,nullptr);
        if(image.image) vkDestroyImage(dev,image.image,nullptr);
        if(image.external) vkFreeMemory(dev,image.external,nullptr);
        image.view={}; image.image={}; image.external={};
    }
    void bindWgc(ID3D11Texture2D* input,Slot& slot,int x,int y) {
        D3D11_TEXTURE2D_DESC d{};
        input->GetDesc(&d);
        if(x<0 || y<0 || uint64_t(x)+width>d.Width || uint64_t(y)+height>d.Height || d.ArraySize!=1 || d.MipLevels!=1 ||
           d.SampleDesc.Count!=1 || d.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT ||
           !(d.MiscFlags&D3D11_RESOURCE_MISC_SHARED_NTHANDLE) ||
           (d.MiscFlags&D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) {
            std::fprintf(stderr,"[vk-wgc] %ux%u flags=%x format=%u region=%d,%d %ux%u\n",
                         d.Width,d.Height,d.MiscFlags,unsigned(d.Format),x,y,width,height);
            throw std::runtime_error("WGC direct import needs an unkeyed shared HDR surface covering the window");
        }
        slot.left=x; slot.top=y;
        static constexpr GUID key{0xd08214db,0x976e,0x4faf,{0xb9,0x84,0x20,0x72,0x2f,0xfe,0x06,0xc9}};
        ComPtr<Export> token;
        UINT size=sizeof(Export*);
        auto result=input->GetPrivateData(key,&size,token.GetAddressOf());
        if(result==DXGI_ERROR_NOT_FOUND) {
            ComPtr<IDXGIResource1> dx;
            hr(input->QueryInterface(IID_PPV_ARGS(&dx)),"WGC resource");
            token.Attach(new Export);
            hr(dx->CreateSharedHandle(nullptr,DXGI_SHARED_RESOURCE_READ,nullptr,&token->handle.value),"export WGC");
            hr(input->SetPrivateDataInterface(key,token.Get()),"WGC handle cache");
        } else hr(result,"WGC token");
        if(!token) throw std::runtime_error("Empty WGC token");
        Import* found=nullptr;
        for(auto& image:poolImages)
            if(image.token.Get()==token.Get()) { found=&image; break; }
        if(!found) {
            for(auto& image:poolImages) if(!image.token) {found=&image;break;}
            // A capture restart can replace the entire pool at the same size.
            if(!found) {
                drain();
                for(auto& old:slots) old.borrowed={};
                for(auto& image:poolImages) {destroyImage(image);image.token.Reset();}
                found=&poolImages[0];
            }
            found->token=token;
            if(trial.dxCompute) {
                hr(dxProxy.device->OpenSharedHandle(token->handle.value,IID_PPV_ARGS(&found->texture)),"open WGC for compute");
                D3D12_HEAP_PROPERTIES heap{};
                D3D12_HEAP_FLAGS flags{};
                const auto rc=found->texture->GetHeapProperties(&heap,&flags);
                std::fprintf(stderr,"[dx-proxy] CPU access=%u usage=%u heap_hr=%lx heap=%d page=%d layout=%d\n",
                    d.CPUAccessFlags,d.Usage,rc,int(heap.Type),int(heap.CPUPageProperty),
                    int(found->texture->GetDesc().Layout));
            }
            importImage(*found,token->handle.value,wgcKind,d.Width,d.Height);
            ++direct->imports;
        }
        for(const auto& lease:leases)
            if(slots[lease.slot].borrowed==found->image)
                throw std::runtime_error("WGC returned a leased surface");
        if(trial.lean && slot.borrowed==found->image) {
            ++direct->rebound;
            return;
        }
        if(trial.dxCompute) slot.dxSource=found->texture;
        slot.borrowed=found->image;
        bindImage(*found,slot.set,0);
        if(slot.proxySet) bindImage(*found,slot.proxySet,0);
        if(boxSampler){
            VkDescriptorImageInfo image{boxSampler,found->view,VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,slot.proxySet,6,0,1,
                                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,&image};
            vkUpdateDescriptorSets(dev,1,&wr,0,nullptr);
        }
    }
    void openShared(SharedImage& s,ID3D12Device* allocator,ID3D11Device5* device,
                    VkDescriptorSet set,uint32_t binding,uint32_t w,uint32_t h) {
        // A committed resource gives both APIs the same allocation and layout.
        // D3D12 is only an allocator. WGC and Vulkan each own one side of the handoff.
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width=w; d.Height=h;
        d.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.DepthOrArraySize=d.MipLevels=d.SampleDesc.Count=1;
        d.Flags=D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS|D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if(trial.dxCompute && binding==3) d.Flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hr(allocator->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_SHARED,&d,D3D12_RESOURCE_STATE_COMMON,
                                             nullptr,IID_PPV_ARGS(&s.texture)),"shared texture");
        Nt handle;
        hr(allocator->CreateSharedHandle(s.texture.Get(),nullptr,GENERIC_ALL,nullptr,&handle.value),"share input");
        hr(device->OpenSharedResource1(handle.value,IID_PPV_ARGS(&s.input)),"open input");
        importImage(s,handle.value,kind,w,h);
        bindImage(s,set,binding);
    }
    void importImage(SharedImage& s,HANDLE nt,VkExternalMemoryHandleTypeFlagBits type,uint32_t w,uint32_t h) {
        VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,nullptr,type};
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,&ext};
        ci.imageType=VK_IMAGE_TYPE_2D;
        ci.format=VK_FORMAT_R16G16B16A16_SFLOAT;
        ci.extent={w,h,1};
        ci.arrayLayers=ci.mipLevels=1;
        ci.samples=VK_SAMPLE_COUNT_1_BIT;
        ci.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        check(vkCreateImage(dev,&ci,nullptr,&s.image),"external image");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(dev,s.image,&req);
        VkMemoryWin32HandlePropertiesKHR prop{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        check(vkGetMemoryWin32HandlePropertiesKHR(dev,type,nt,&prop),"resource memory types");
        auto mask=req.memoryTypeBits&prop.memoryTypeBits;
        if(!mask) throw std::runtime_error("No compatible external heap");
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,nullptr,s.image};
        VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,&dedicated,
                                             type,nt};
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&imp,req.size,uint32_t(__builtin_ctz(mask))};
        check(vkAllocateMemory(dev,&ai,nullptr,&s.external),"import resource");
        check(vkBindImageMemory(dev,s.image,s.external,0),"bind resource");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image=s.image; vi.viewType=VK_IMAGE_VIEW_TYPE_2D; vi.format=ci.format;
        vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        check(vkCreateImageView(dev,&vi,nullptr,&s.view),"source view");
    }
    void bindImage(const SharedImage& s,VkDescriptorSet set,uint32_t binding) {
        VkDescriptorImageInfo image{VK_NULL_HANDLE,s.view,VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,set,binding,0,1,
                                VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,&image};
        vkUpdateDescriptorSets(dev,1,&wr,0,nullptr);
    }

    uint32_t queueFamily=0;
#ifdef HEXEN_VK_PRIME
#include "vulkan_motion_shadow.hpp"
#include "vulkan_framewarp.hpp"
#endif
    ~Renderer() override {
        const auto actualDepth=captureAhead?2u:depth;
        pacing.report("wait",actualDepth);
        acquisition.report("acquire",actualDepth);
        submission.report("submit",actualDepth);
        presentation.report("present",actualDepth);
        if(observer.joinable()) {
            {
                std::lock_guard<std::mutex> guard(lock);
                quitting=true;
            }
            cv.notify_one();
            observer.join();
            if(direct) direct->superseded+=superseded;
            if(expired) std::fprintf(stderr,"[vk-stage] expired inputs=%llu\n",(unsigned long long)expired);
        }
        if(probeThread.joinable()) {
            {
                std::lock_guard<std::mutex> guard(probeLock);
                probeStop=true;
            }
            probeWake.notify_one();
            probeThread.join();
        }
        dxProxy.drain();
        if(restoreProtection) protection->SetMultithreadProtected(FALSE);
        if(dev && vkDeviceWaitIdle) {
            auto idle=vkDeviceWaitIdle(dev);
            // Includes an interrupted acquire or an exception after submit.
            while(!leases.empty()) releaseOldest();
            for(auto& image:poolImages) destroyImage(image);
            if(queryPool) {
                if(clocks && idle==VK_SUCCESS) for(int i=0;i<3;++i) collectTimes(i);
                vkDestroyQueryPool(dev,queryPool,nullptr);
                if(elapsedPool) vkDestroyQueryPool(dev,elapsedPool,nullptr);
            }
#ifdef HEXEN_VK_PRIME
            for(auto& o:outputs) for(auto fb:o.withHistory) if(fb) vkDestroyFramebuffer(dev,fb,nullptr);
            if(historyResolve) vkDestroyPipeline(dev,historyResolve,nullptr);
            if(historyPass) vkDestroyRenderPass(dev,historyPass,nullptr);
            if(shadow) destroy_motion(idle==VK_SUCCESS);
            if(trial.warp) {
                if(idle==VK_SUCCESS && warp.stamp.id) {
                    // Rendering has stopped. Never throw from cleanup.
                    try {retireWarpTime();} catch(...) {}
                }
                if(idle==VK_SUCCESS && warp.probeRow!=SIZE_MAX) {
                    try {retireWarpProbe();} catch(...) {}
                }
                destroyWarp();
            }
#endif
            if(verification.mapped) vkUnmapMemory(dev,verification.mem);
            if(verification.handle) vkDestroyBuffer(dev,verification.handle,nullptr);
            if(verification.mem) vkFreeMemory(dev,verification.mem,nullptr);
            if(captureSem) vkDestroySemaphore(dev,captureSem,nullptr);
            if(finishSem) vkDestroySemaphore(dev,finishSem,nullptr);
            for(auto& s: slots) {
                destroyImage(s);
                destroyImage(s.grid);
                for(auto& tile:s.tiles) destroyImage(tile);
                for(auto& b: s.data) {
                    if(b.view) vkDestroyBufferView(dev,b.view,nullptr);
                    if(b.mapped) vkUnmapMemory(dev,b.mem);
                    if(b.handle) vkDestroyBuffer(dev,b.handle,nullptr);
                    if(b.mem) vkFreeMemory(dev,b.mem,nullptr);
                }
                if(s.available) vkDestroySemaphore(dev,s.available,nullptr);
                if(s.fence) vkDestroyFence(dev,s.fence,nullptr);
            }
            for(auto& i:outputs) {
                if(i.framebuffer) vkDestroyFramebuffer(dev,i.framebuffer,nullptr);
                if(i.ready) vkDestroySemaphore(dev,i.ready,nullptr);
                if(i.view) vkDestroyImageView(dev,i.view,nullptr);
            }
#ifdef HEXEN_VK_FRAGMENT
            if(renderPass) vkDestroyRenderPass(dev,renderPass,nullptr);
#endif
            if(chain) vkDestroySwapchainKHR(dev,chain,nullptr);
            if(inputPool) vkDestroyCommandPool(dev,inputPool,nullptr);
            if(pool) vkDestroyCommandPool(dev,pool,nullptr);
            if(descriptors) vkDestroyDescriptorPool(dev,descriptors,nullptr);
            for(auto p:{proxy,flow,resolve}) if(p) vkDestroyPipeline(dev,p,nullptr);
            if(layout) vkDestroyPipelineLayout(dev,layout,nullptr);
            if(setLayout) vkDestroyDescriptorSetLayout(dev,setLayout,nullptr);
            if(boxSampler) vkDestroySampler(dev,boxSampler,nullptr);
        }
        if(dev && vkDestroyDevice) vkDestroyDevice(dev,nullptr);
        if(surface) vkDestroySurfaceKHR(instance,surface,nullptr);
        if(instance && vkDestroyInstance) vkDestroyInstance(instance,nullptr);
        if(dll) FreeLibrary(dll);
    }

    // One transient buffer per slot. Rewritten before use within the same
    // submission. No host or next-frame reads.
    void allocate_tile(Buffer& b,uint32_t bytes) {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size=bytes;
        ci.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TILE_MEMORY_BIT_QCOM;
        check(vkCreateBuffer(dev,&ci,nullptr,&b.handle),"tile storage buffer");
        VkTileMemoryRequirementsQCOM tile{VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM};
        VkMemoryRequirements2 info{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,&tile};
        VkBufferMemoryRequirementsInfo2 query{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,nullptr,b.handle};
        vkGetBufferMemoryRequirements2(dev,&query,&info);
        for(uint32_t j=0;j<memory.memoryTypeCount;++j) {
            const auto& heap=memory.memoryHeaps[memory.memoryTypes[j].heapIndex];
            if(!(info.memoryRequirements.memoryTypeBits&(1u<<j)) ||
               !(heap.flags&VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) || !tile.size || tile.size>heap.size) continue;
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,tile.size,j};
            check(vkAllocateMemory(dev,&ai,nullptr,&b.mem),"tile storage allocation");
            check(vkBindBufferMemory(dev,b.handle,b.mem,0),"tile storage binding");
            std::fprintf(stderr,"[vk-hpm] scratch=%u bytes allocated=%llu heap=%llu\n",bytes,
                         (unsigned long long)tile.size,(unsigned long long)heap.size);
            return;
        }
        throw std::runtime_error("No tile memory type for storage");
    }
    void allocate(Buffer& b,uint32_t bytes,bool typed=false,bool proxyGrid=false,bool indirect=false) {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size=bytes;
        const uint32_t families[]={inputFamily,queueFamily};
        if(proxyGrid && inputFamily!=queueFamily) {
            ci.sharingMode=VK_SHARING_MODE_CONCURRENT;
            ci.queueFamilyIndexCount=2;
            ci.pQueueFamilyIndices=families;
        }
        ci.usage=&b==&verification ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if(typed) ci.usage=VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
        if(indirect) ci.usage|=VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
        if(trial.tiled && !proxyGrid && &b!=&verification) ci.usage|=VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        check(vkCreateBuffer(dev,&ci,nullptr,&b.handle),"storage buffer");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev,b.handle,&req);
        auto want=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        uint32_t type=UINT32_MAX;
        for(uint32_t j=0;j<memory.memoryTypeCount;j++) {
            auto flags=memory.memoryTypes[j].propertyFlags;
            if((req.memoryTypeBits&(1u<<j)) && (flags&want)==want) {
                type=j;
                if(flags&VK_MEMORY_PROPERTY_HOST_CACHED_BIT) break;
            }
        }
        if(type==UINT32_MAX) throw std::runtime_error("Coherent UMA storage unavailable");
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,req.size,type};
        check(vkAllocateMemory(dev,&alloc,nullptr,&b.mem),"allocate storage");
        check(vkBindBufferMemory(dev,b.handle,b.mem,0),"bind storage");
        check(vkMapMemory(dev,b.mem,0,VK_WHOLE_SIZE,0,&b.mapped),"map storage");
    }
    template<size_t N> void compile(VkPipeline& p,const char* name,const uint32_t (&words)[N],VkPipelineLayout custom=VK_NULL_HANDLE) {
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize=N*4;
        module.pCode=words;
        VkShaderModule shader{};
        check(vkCreateShaderModule(dev,&module,nullptr,&shader),"shader");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,nullptr,0,VK_SHADER_STAGE_COMPUTE_BIT,shader,name};
        ci.layout=custom?custom:layout;
        auto result=vkCreateComputePipelines(dev,VK_NULL_HANDLE,1,&ci,nullptr,&p);
        vkDestroyShaderModule(dev,shader,nullptr);
        check(result,name);
    }

#ifdef HEXEN_VK_FRAGMENT
    // The proxy and motion stages are unchanged. Only the full-screen
    // reconstruction moves to a color attachment, with no intermediate blit.
    VkRenderPass renderPass{},historyPass{};
    VkPipeline historyResolve{};
    bool checkingHistory=false;
    void graphics(bool dual=false) {
        auto& pass=dual?historyPass:renderPass;
        const uint32_t count=dual?(trial.warpPair?3:2):1;
        VkAttachmentDescription target{};
        target.format=VK_FORMAT_R16G16B16A16_SFLOAT;
        target.samples=VK_SAMPLE_COUNT_1_BIT;
        target.loadOp=target.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        target.storeOp=VK_ATTACHMENT_STORE_OP_STORE;
        target.stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
        target.initialLayout=target.finalLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentDescription targets[]={target,target,target};
        VkAttachmentReference refs[]={{0,target.initialLayout},{1,target.initialLayout},{2,target.initialLayout}};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount=count; sub.pColorAttachments=refs;
        VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,nullptr,0,count,targets,1,&sub};
        check(vkCreateRenderPass(dev,&rp,nullptr,&pass),"render pass");
        for(auto& o:outputs) {
            VkImageView views[]={o.view,VK_NULL_HANDLE,VK_NULL_HANDLE};
            VkFramebufferCreateInfo fb{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,nullptr,0,
                                        pass,count,views,width,height,1};
#ifdef HEXEN_VK_PRIME
            if(dual){
                for(unsigned k=0;k<3;k++){
                    views[1]=warp.real[k].view;
                    if(trial.warpPair) views[2]=warp.original[k].view;
                    check(vkCreateFramebuffer(dev,&fb,nullptr,&o.withHistory[k]),"history framebuffer");
                }
                continue;
            }
#endif
            check(vkCreateFramebuffer(dev,&fb,nullptr,&o.framebuffer),"output framebuffer");
        }
        VkPipelineShaderStageCreateInfo shaders[2]{};
        auto module=[&](int i,const auto& words,VkShaderStageFlagBits stage,const char* name) {
            auto& s=shaders[i];
            s.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            s.pName=name; s.stage=stage;
            VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,nullptr,0,sizeof(words),words};
            check(vkCreateShaderModule(dev,&code,nullptr,&s.module),"graphics shader");
        };
        auto cleanup=[&] {
            for(auto& s:shaders) if(s.module) vkDestroyShaderModule(dev,s.module,nullptr);
        };
        try {
            module(0,vs_spv,VK_SHADER_STAGE_VERTEX_BIT,"vs");
#ifdef HEXEN_VK_PRIME
            if(dual && trial.warpPair) module(1,vkFragmentPairHistoryTiled_spv,VK_SHADER_STAGE_FRAGMENT_BIT,"vkFragment");
            else if(dual) module(1,vkFragmentHistoryTiled_spv,VK_SHADER_STAGE_FRAGMENT_BIT,"vkFragment");
            else if(captureProxy && trial.tiled) module(1,vkFragmentCaptureTiled_spv,VK_SHADER_STAGE_FRAGMENT_BIT,"vkFragment");
            else if(captureProxy) module(1,vkFragmentCapture_spv,VK_SHADER_STAGE_FRAGMENT_BIT,"vkFragment");
            else if(trial.tiled) module(1,vkFragmentTiled_spv,VK_SHADER_STAGE_FRAGMENT_BIT,"vkFragment");
            else
#endif
            if(shared) module(1,vkFragmentShared_spv,VK_SHADER_STAGE_FRAGMENT_BIT,"vkFragment");
            else module(1,vkFragment_spv,VK_SHADER_STAGE_FRAGMENT_BIT,"vkFragment");
            VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo triangles{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            triangles.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkViewport viewport{0,0,float(width),float(height),0,1};
            VkRect2D area{{0,0},{width,height}};
            VkPipelineViewportStateCreateInfo view{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                    nullptr,0,1,&viewport,1,&area};
            VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            raster.lineWidth=1;
            VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            samples.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT;
            VkPipelineColorBlendAttachmentState rgba{};
            rgba.colorWriteMask=0xf;
            VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            VkPipelineColorBlendAttachmentState masks[]={rgba,rgba,rgba};
            blend.attachmentCount=count; blend.pAttachments=masks;
            VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            ci.stageCount=2; ci.pStages=shaders;
            ci.pVertexInputState=&vertex; ci.pInputAssemblyState=&triangles; ci.pViewportState=&view;
            ci.pRasterizationState=&raster; ci.pMultisampleState=&samples; ci.pColorBlendState=&blend;
            ci.layout=layout; ci.renderPass=pass;
            check(vkCreateGraphicsPipelines(dev,VK_NULL_HANDLE,1,&ci,nullptr,dual?&historyResolve:&resolve),"graphics pipeline");
        } catch(...) { cleanup(); throw; }
        cleanup();
    }
    static constexpr auto targetUsage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    static constexpr auto outputLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    static constexpr auto writer=VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    static constexpr auto outputAccess=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    static constexpr auto readers=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    static constexpr auto shaderStages=VK_SHADER_STAGE_COMPUTE_BIT|VK_SHADER_STAGE_FRAGMENT_BIT;
    static constexpr auto queues=VK_QUEUE_COMPUTE_BIT|VK_QUEUE_GRAPHICS_BIT;
#else
    static constexpr auto targetUsage=VK_IMAGE_USAGE_STORAGE_BIT;
    static constexpr auto outputLayout=VK_IMAGE_LAYOUT_GENERAL;
    static constexpr auto writer=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    static constexpr auto outputAccess=VK_ACCESS_SHADER_WRITE_BIT;
    static constexpr auto readers=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    static constexpr auto shaderStages=VK_SHADER_STAGE_COMPUTE_BIT;
    static constexpr auto queues=VK_QUEUE_COMPUTE_BIT;
#endif
    void init(HWND window,ID3D11Device* d,uint32_t w,uint32_t h,int a,int b,int x,int y,bool verify) {
        width=w; height=h; gridBytes=x*y*8;
        if(!w || !h || w>8192 || h>8192 || !IsWindow(window)) throw std::runtime_error("Vulkan window dimensions");
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        hr(d->QueryInterface(IID_PPV_ARGS(&dx)),"WGC device");
        hr(dx->GetAdapter(&adapter),"WGC adapter");
        hr(adapter->GetDesc(&desc),"WGC LUID");
        d->GetImmediateContext(&context);
        if(captureProxy) {
            compactWidth=std::max(a,x);
            compactHeight=b+y;
            hr(context.As(&protection),"capture multithread");
            restoreProtection=!protection->SetMultithreadProtected(TRUE);
            if(!protection->GetMultithreadProtected()) throw std::runtime_error("Capture context not protected");
        }
        D3D11_TEXTURE2D_DESC tex{};
        tex.Width=w; tex.Height=h; tex.MipLevels=tex.ArraySize=tex.SampleDesc.Count=1;
        tex.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
        tex.Usage=D3D11_USAGE_STAGING; tex.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if(!shared) hr(d->CreateTexture2D(&tex,nullptr,&staging),"Vulkan WGC bridge");
        dll=LoadLibraryExW(L"vulkan-1.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!dll) throw std::runtime_error("Missing Vulkan loader");
        auto get=reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll,"vkGetInstanceProcAddr"));
        if(!get) throw std::runtime_error("Missing Vulkan entry");
        auto create=reinterpret_cast<PFN_vkCreateInstance>(get(nullptr,"vkCreateInstance"));
        if(!create) throw std::runtime_error("Missing Vulkan instance entry");
        const char* extensions[]={"VK_KHR_surface","VK_KHR_win32_surface","VK_EXT_swapchain_colorspace"};
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName="HexEn Async"; app.apiVersion=VK_API_VERSION_1_2;
        if(trial.host) {
            auto enumerate=reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr,"vkEnumerateInstanceVersion"));
            uint32_t loader=0;
            if(!enumerate || enumerate(&loader)!=VK_SUCCESS || loader<VK_API_VERSION_1_4)
                throw std::runtime_error("Host copy trial needs a Vulkan 1.4 loader");
            app.apiVersion=VK_API_VERSION_1_4;
        }
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo=&app; ci.enabledExtensionCount=3; ci.ppEnabledExtensionNames=extensions;
        check(create(&ci,nullptr,&instance),"instance");
#define LOAD(fn) vk##fn=reinterpret_cast<PFN_vk##fn>(get(instance,"vk" #fn)); if(!vk##fn) throw std::runtime_error(#fn);
        VK_INSTANCE_LIST(LOAD)
#undef LOAD
        VkWin32SurfaceCreateInfoKHR win{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        win.hwnd=window; win.hinstance=GetModuleHandleW(nullptr);
        check(vkCreateWin32SurfaceKHR(instance,&win,nullptr,&surface),"window surface");
        uint32_t n=0;
        check(vkEnumeratePhysicalDevices(instance,&n,nullptr),"adapter count");
        std::vector<VkPhysicalDevice> devices(n);
        check(vkEnumeratePhysicalDevices(instance,&n,devices.data()),"adapters");
        VkPhysicalDevice pd{};
        for(auto candidate:devices) {
            VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&id};
            vkGetPhysicalDeviceProperties2(candidate,&props);
            if(props.properties.apiVersion<app.apiVersion) continue;
#ifdef HEXEN_VK_TYPED
            if(props.properties.limits.maxTexelBufferElements<gridBytes/8) continue;
            VkFormatProperties texels{};
            vkGetPhysicalDeviceFormatProperties(candidate,VK_FORMAT_R16G16B16A16_SFLOAT,&texels);
            if(!(texels.bufferFeatures&VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) continue;
#endif
            if(props.properties.vendorID==0x5143 && id.deviceLUIDValid &&
               !memcmp(id.deviceLUID,&desc.AdapterLuid,8) &&
               props.properties.limits.maxStorageBufferRange>=w*h*8) {pd=candidate;break;}
        }
        if(!pd) throw std::runtime_error("No native Adreno matching WGC");
        vkGetPhysicalDeviceMemoryProperties(pd,&memory);
        vkGetPhysicalDeviceQueueFamilyProperties(pd,&n,nullptr);
        std::vector<VkQueueFamilyProperties> families(n);
        vkGetPhysicalDeviceQueueFamilyProperties(pd,&n,families.data());
        uint32_t family=0;
        for(;family<n;family++) {
            VkBool32 supports{};
            check(vkGetPhysicalDeviceSurfaceSupportKHR(pd,family,surface,&supports),"present queue");
            if(supports && (families[family].queueFlags&queues)==queues) break;
        }
        if(family==n) throw std::runtime_error("No compute present queue");
        queueFamily=family;
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,nullptr,VK_SEMAPHORE_TYPE_TIMELINE,0};
        VkPhysicalDeviceExternalSemaphoreInfo si{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,&type,fenceKind};
        VkExternalSemaphoreProperties sp{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
        vkGetPhysicalDeviceExternalSemaphoreProperties(pd,&si,&sp);
        if(shared && !(sp.externalSemaphoreFeatures&VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT))
            throw std::runtime_error("Vulkan timeline import unavailable");
        if(shared) {
            VkPhysicalDeviceExternalImageFormatInfo fmt{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,nullptr,kind};
            VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,&fmt};
            query.format=VK_FORMAT_R16G16B16A16_SFLOAT;
            query.type=VK_IMAGE_TYPE_2D;
            query.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            VkExternalImageFormatProperties props{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 caps{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,&props};
            check(vkGetPhysicalDeviceImageFormatProperties2(pd,&query,&caps),"external format");
            if(!(props.externalMemoryProperties.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
                throw std::runtime_error("No FP16 texture import");
            if(direct) {
                fmt.handleType=wgcKind;
                check(vkGetPhysicalDeviceImageFormatProperties2(pd,&query,&caps),"WGC external format");
                if(!(props.externalMemoryProperties.externalMemoryFeatures&VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
                    throw std::runtime_error("No FP16 WGC import");
            }
        }
        inputFamily=family;
        if(lane==1 && families[family].queueCount<2)
            throw std::runtime_error("No second Vulkan queue");
        if(lane==2 || lane==3) {
            for(uint32_t k=0;k<n;++k)
                if((families[k].queueFlags&VK_QUEUE_COMPUTE_BIT) &&
                   !(families[k].queueFlags&VK_QUEUE_GRAPHICS_BIT)) {inputFamily=k;break;}
            if(inputFamily==family && lane==2) throw std::runtime_error("No separate Vulkan compute family");
        }
        const bool second=lane==1 || (lane==3 && families[family].queueCount>=2);
        if(lane==3) routing.configure(second,inputFamily!=family);
        float priorities[]={1.f,1.f};
        float computePrio=(trial.lowCompute || trial.highCompute)?0.5f:1.f;
        VkDeviceQueueCreateInfo q[]={
            {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,nullptr,0,family,second?2u:1u,priorities},
            {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,nullptr,0,inputFamily,1,&computePrio}};
        VkPhysicalDevicePresentIdFeaturesKHR ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,nullptr,VK_TRUE};
        VkPhysicalDevicePresentWaitFeaturesKHR waits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR,&ids,VK_TRUE};
        VkPhysicalDeviceFeatures features{};
        features.shaderStorageImageWriteWithoutFormat=targetUsage==VK_IMAGE_USAGE_STORAGE_BIT;
        std::vector<const char*> required{"VK_KHR_swapchain","VK_KHR_present_id","VK_KHR_present_wait",
                                "VK_KHR_external_semaphore_win32","VK_KHR_external_memory_win32"};
        // Diagnostic only. A denied request must fail the run, never
        // silently substitute a default queue or change system settings.
        VkDeviceQueueGlobalPriorityCreateInfoKHR priority{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR,
                                                         nullptr,trial.lowCompute?VK_QUEUE_GLOBAL_PRIORITY_LOW_KHR:VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR};
        if(trial.high) {
            required.push_back(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
            q[0].pNext=&priority;
        } else if(trial.highCompute || trial.lowCompute) {
            if(inputFamily==family) throw std::runtime_error("Compute queue global priority requires separate compute family");
            required.push_back(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
            q[1].pNext=&priority;
        }
        VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,&waits};
        dc.pEnabledFeatures=&features; dc.queueCreateInfoCount=inputFamily!=family?2:1; dc.pQueueCreateInfos=q;
        VkPhysicalDeviceTimelineSemaphoreFeatures timelines{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,nullptr,VK_TRUE};
        ids.pNext=&timelines;
        VkPhysicalDeviceTileMemoryHeapFeaturesQCOM tile{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM};
        if(hpm || shadow==Tile) {
            required.push_back(VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME);
            uint32_t count=0;
            check(vkEnumerateDeviceExtensionProperties(pd,nullptr,&count,nullptr),"extension count");
            std::vector<VkExtensionProperties> exts(count);
            check(vkEnumerateDeviceExtensionProperties(pd,nullptr,&count,exts.data()),"extensions");
            if(std::none_of(exts.begin(),exts.end(),[](const auto& e){
                return !strcmp(e.extensionName,VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME);
            })) throw std::runtime_error("Adreno tile heap unavailable");
            VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&tile};
            vkGetPhysicalDeviceFeatures2(pd,&supported);
            if(!tile.tileMemoryHeap) throw std::runtime_error("Tile memory feature unavailable");
            timelines.pNext=&tile;
        }
        VkPhysicalDeviceImageProcessingFeaturesQCOM ip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM};
        if(shadow || trial.warp) {
            VkPhysicalDeviceFeatures2 available{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&ip};
            vkGetPhysicalDeviceFeatures2(pd,&available);
            VkPhysicalDeviceImageProcessingPropertiesQCOM limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_PROPERTIES_QCOM};
            VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&limits};
            vkGetPhysicalDeviceProperties2(pd,&props);
            if(!ip.textureBlockMatch || !available.features.shaderStorageImageExtendedFormats ||
               limits.maxBlockMatchRegion.width<8 || limits.maxBlockMatchRegion.height<8)
                throw std::runtime_error("R8 storage or 8x8 Qualcomm block match unavailable");
            if(trial.fieldBox){
                VkFormatProperties3 flags{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
                VkFormatProperties2 format{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,&flags};
                vkGetPhysicalDeviceFormatProperties2(pd,VK_FORMAT_R16G16B16A16_SFLOAT,&format);
                auto fits=[&](int gw,int gh){
                    if(gw<=0 || gh<=0) return false;
                    int fw=std::min(gw,(int(w)*gh+int(h)/2)/int(h));
                    int fh=std::min(gh,(int(h)*gw+int(w)/2)/int(w));
                    return fw>0 && fh>0 && w>=uint32_t(fw) && h>=uint32_t(fh) &&
                        w<=fw*limits.maxBoxFilterBlockSize.width && h<=fh*limits.maxBoxFilterBlockSize.height;
                };
                if(!ip.textureBoxFilter || !(flags.optimalTilingFeatures&VK_FORMAT_FEATURE_2_BOX_FILTER_SAMPLED_BIT_QCOM)
                   || !direct || captureProxy || !trial.ring || !trial.tiled || !fits(x,y) || (b && !fits(a,b)))
                    throw std::runtime_error("Unsupported QCOM box grid or capture route");
            }
            features.shaderStorageImageExtendedFormats=VK_TRUE;
            ip={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM,timelines.pNext};
            ip.textureBlockMatch=VK_TRUE;
            ip.textureBoxFilter=trial.fieldBox;
            timelines.pNext=&ip;
            required.push_back(VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME);
            required.push_back(VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME);
        }
        if(clocks || trial.warpQueue) {
            auto enumerate=reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR>(
                get(instance,"vkGetPhysicalDeviceCalibrateableTimeDomainsKHR"));
            if(!enumerate) throw std::runtime_error("No calibrated timestamps");
            uint32_t count=0;
            check(enumerate(pd,&count,nullptr),"clock domain count");
            std::vector<VkTimeDomainKHR> domains(count);
            check(enumerate(pd,&count,domains.data()),"clock domains");
            for(auto domain:{VK_TIME_DOMAIN_DEVICE_KHR,VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR})
                if(std::find(domains.begin(),domains.end(),domain)==domains.end())
                    throw std::runtime_error("Device and QPC clock domains required");
            // The proxy and resolve can have different timestamp widths.
            auto mask=[&](uint32_t f) {
                const auto bits=families[f].timestampValidBits;
                if(bits<32 || bits>64) throw std::runtime_error("Missing queue timestamps");
                return ~uint64_t(0)>>(64-bits);
            };
            proxyMask=mask(inputFamily);
            drawMask=mask(family);
            VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            vkGetPhysicalDeviceProperties2(pd,&props);
            tickMs=props.properties.limits.timestampPeriod*1e-6;
            LARGE_INTEGER hz{}; QueryPerformanceFrequency(&hz);
            qpcMs=1000./double(hz.QuadPart);
            required.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
        }
        VkPhysicalDeviceImageProcessing2FeaturesQCOM windowMatch{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_FEATURES_QCOM};
        if(trial.window || trial.warp) {
            VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&windowMatch};
            vkGetPhysicalDeviceFeatures2(pd,&supported);
            VkPhysicalDeviceImageProcessing2PropertiesQCOM limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_PROPERTIES_QCOM};
            VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&limits};
            vkGetPhysicalDeviceProperties2(pd,&props);
            if(!windowMatch.textureBlockMatch2 || limits.maxBlockMatchWindow.width<9 ||
               limits.maxBlockMatchWindow.height<9) throw std::runtime_error("9x9 QCOM window unavailable");
            required.push_back(VK_QCOM_IMAGE_PROCESSING_2_EXTENSION_NAME);
            windowMatch.pNext=timelines.pNext;
            timelines.pNext=&windowMatch;
        }
        VkPhysicalDeviceElapsedTimerQueryFeaturesQCOM elapsed{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ELAPSED_TIMER_QUERY_FEATURES_QCOM};
        if(trial.elapsed) {
            VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&elapsed};
            vkGetPhysicalDeviceFeatures2(pd,&supported);
            if(!elapsed.elapsedTimerQuery) throw std::runtime_error("No QCOM elapsed timer");
            required.push_back(VK_QCOM_ELAPSED_TIMER_QUERY_EXTENSION_NAME);
            elapsed.pNext=timelines.pNext;
            timelines.pNext=&elapsed;
        }
        VkPhysicalDeviceHostImageCopyFeatures host{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES};
        if(trial.host) {
            VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&host};
            vkGetPhysicalDeviceFeatures2(pd,&supported);
            if(!host.hostImageCopy) throw std::runtime_error("Host image copy unavailable");
            VkPhysicalDeviceHostImageCopyProperties copy{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_PROPERTIES};
            VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&copy};
            vkGetPhysicalDeviceProperties2(pd,&props);
            std::vector<VkImageLayout> layouts(copy.copyDstLayoutCount);
            copy.pCopyDstLayouts=layouts.data();
            vkGetPhysicalDeviceProperties2(pd,&props);
            if(std::find(layouts.begin(),layouts.end(),VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)==layouts.end())
                throw std::runtime_error("No host transfer to read-only layout");
            VkPhysicalDeviceImageFormatInfo2 image{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
            image.format=VK_FORMAT_R16G16B16A16_SFLOAT;
            image.type=VK_IMAGE_TYPE_2D;
            image.tiling=VK_IMAGE_TILING_OPTIMAL;
            image.usage=VK_IMAGE_USAGE_HOST_TRANSFER_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
            VkImageFormatProperties2 limits{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            check(vkGetPhysicalDeviceImageFormatProperties2(pd,&image,&limits),"FP16 host upload format");
            host.pNext=timelines.pNext;
            timelines.pNext=&host;
        }
        VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR latest{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR};
        // EXT cubic defaults to Catmull-Rom. Check the exact history view in initWarp.
        if(trial.fieldCubic) required.push_back(VK_EXT_FILTER_CUBIC_EXTENSION_NAME);
        if(trial.latestReady) {
            uint32_t count=0;
            check(vkEnumerateDeviceExtensionProperties(pd,nullptr,&count,nullptr),"extension count");
            std::vector<VkExtensionProperties> exts(count);
            check(vkEnumerateDeviceExtensionProperties(pd,nullptr,&count,exts.data()),"extensions");
            if(std::none_of(exts.begin(),exts.end(),[](const auto& e){
                return !strcmp(e.extensionName,VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
            })) throw std::runtime_error("KHR FIFO Latest Ready unavailable");
            VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&latest};
            vkGetPhysicalDeviceFeatures2(pd,&supported);
            if(!latest.presentModeFifoLatestReady) throw std::runtime_error("FIFO Latest Ready feature unavailable");
            required.push_back(VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
            latest.pNext=timelines.pNext;
            timelines.pNext=&latest;
        }
        dc.enabledExtensionCount=uint32_t(required.size()); dc.ppEnabledExtensionNames=required.data();
        check(vkCreateDevice(pd,&dc,nullptr,&dev),"Vulkan device");
#define LOAD(fn) vk##fn=reinterpret_cast<PFN_vk##fn>(vkGetDeviceProcAddr(dev,"vk" #fn)); if(!vk##fn) throw std::runtime_error(#fn);
        VK_DEVICE_LIST(LOAD)
#undef LOAD
        if(trial.host) {
            hostUpload=reinterpret_cast<PFN_vkCopyMemoryToImage>(vkGetDeviceProcAddr(dev,"vkCopyMemoryToImage"));
            hostTransition=reinterpret_cast<PFN_vkTransitionImageLayout>(vkGetDeviceProcAddr(dev,"vkTransitionImageLayout"));
            if(!hostUpload || !hostTransition) throw std::runtime_error("Missing 1.4 host transfer functions");
        }
        if(hpm || shadow==Tile) {
            bindTile=reinterpret_cast<PFN_vkCmdBindTileMemoryQCOM>(vkGetDeviceProcAddr(dev,"vkCmdBindTileMemoryQCOM"));
            if(!bindTile) throw std::runtime_error("No Adreno tile binding");
        }
        if(clocks || trial.warpQueue) {
            calibrate=reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
                vkGetDeviceProcAddr(dev,"vkGetCalibratedTimestampsKHR"));
            if(!calibrate) throw std::runtime_error("Missing GPU calibration");
        }
        if(clocks || trial.warpDraw) {
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType=VK_QUERY_TYPE_TIMESTAMP; qi.queryCount=12;
            check(vkCreateQueryPool(dev,&qi,nullptr,&queryPool),"GPU clock pool");
            if(trial.elapsed) {
                qi.queryType=VK_QUERY_TYPE_TIME_ELAPSED_QCOM;
                qi.queryCount=3;
                check(vkCreateQueryPool(dev,&qi,nullptr,&elapsedPool),"elapsed draw queries");
            }
        }
        vkGetDeviceQueue(dev,family,0,&queue);
        vkGetDeviceQueue(dev,inputFamily,lane==1?1:0,&inputQueue);
        if(lane==3 && second) vkGetDeviceQueue(dev,family,1,&secondQueue);
        ComPtr<ID3D11Device5> device5;
        ComPtr<ID3D12Device> allocator;
        hr(d->QueryInterface(IID_PPV_ARGS(&device5)),"D3D11.4");
        hr(context.As(&ctx4),"D3D11.4 context");
        VkSemaphoreCreateInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,&type};
        check(vkCreateSemaphore(dev,&signalInfo,nullptr,&finishSem),"native proxy timeline");
        if(shared) {
            timeline(device5.Get(),captured.GetAddressOf(),captureSem);
            if(clocks && direct) {
                direct->fence.reserve(90000);
                probeThread=std::thread([this]{observeFence();});
            }
            if(!trial.lean || !direct || captureProxy) hr(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&allocator)),"D3D allocator");
            if(trial.dxCompute) dxProxy.init(allocator.Get(),device5.Get(),captured.Get(),w,h,a,b,x,y,trial.directQueue,trial.dxUma,trial.dxCompact);
            if(trial.dxTime) { dxProxy.timing(direct); qpcMs=dxProxy.cpuMs; }
        }

        // The player starts with a hidden 640x360 popup. Win32 WSI can
        // constrain both extents to its current client size. Size our popup
        // before querying the surface, without showing it or taking focus.
        auto sized=[&] {
            RECT client{};
            return GetClientRect(window,&client) && client.right==int(w) && client.bottom==int(h);
        };
        if(!sized()) {
            if(!SetWindowPos(window,nullptr,0,0,int(w),int(h),SWP_ASYNCWINDOWPOS|
                             SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_HIDEWINDOW))
                throw std::runtime_error("Vulkan popup size");
            const auto deadline=GetTickCount64()+200;
            while(!sized() && GetTickCount64()<deadline) Sleep(1);
            if(!sized()) throw std::runtime_error("Vulkan client extent timeout");
        }
        VkSurfaceCapabilitiesKHR caps{};
        check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd,surface,&caps),"WSI capabilities");
        check(vkGetPhysicalDeviceSurfaceFormatsKHR(pd,surface,&n,nullptr),"format count");
        std::vector<VkSurfaceFormatKHR> formats(n);
        check(vkGetPhysicalDeviceSurfaceFormatsKHR(pd,surface,&n,formats.data()),"scRGB formats");
        constexpr auto format=VK_FORMAT_R16G16B16A16_SFLOAT;
        constexpr auto space=VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
        if(w<caps.minImageExtent.width || h<caps.minImageExtent.height ||
           w>caps.maxImageExtent.width || h>caps.maxImageExtent.height)
            throw std::runtime_error("Unsupported scRGB extent");
        if(!(caps.supportedUsageFlags&targetUsage) ||
           !(caps.supportedCompositeAlpha&VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ||
           !std::any_of(formats.begin(),formats.end(),[&](auto v){return v.format==format && v.colorSpace==space;}))
            throw std::runtime_error("No suitable scRGB swapchain");
        VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        sc.surface=surface;
        const auto mode=trial.latestReady?VK_PRESENT_MODE_FIFO_LATEST_READY_KHR:
                        trial.mailbox?VK_PRESENT_MODE_MAILBOX_KHR:VK_PRESENT_MODE_FIFO_KHR;
        if(trial.mailbox || trial.latestReady) {
            check(vkGetPhysicalDeviceSurfacePresentModesKHR(pd,surface,&n,nullptr),"mode count");
            std::vector<VkPresentModeKHR> modes(n);
            check(vkGetPhysicalDeviceSurfacePresentModesKHR(pd,surface,&n,modes.data()),"surface modes");
            if(std::find(modes.begin(),modes.end(),mode)==modes.end())
                throw std::runtime_error("Requested present mode unavailable on this WSI surface");
        }
        sc.minImageCount=std::max(trial.mailbox?4u:3u,caps.minImageCount);
        if(caps.maxImageCount) sc.minImageCount=std::min(sc.minImageCount,caps.maxImageCount);
        sc.imageFormat=format; sc.imageColorSpace=space; sc.imageExtent={w,h}; sc.imageArrayLayers=1;
        sc.imageUsage=targetUsage; sc.preTransform=caps.currentTransform;
        if(trial.warp) {
            VkImageUsageFlags copy=trial.historyTarget?0:VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            if(trial.warp==2) copy|=VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            if((caps.supportedUsageFlags&copy)!=copy) throw std::runtime_error("Framewarp WSI copy unsupported");
            sc.imageUsage|=copy;
        }
        sc.compositeAlpha=VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR; sc.presentMode=mode;
        if(verify) {
            if(!(caps.supportedUsageFlags&VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
                throw std::runtime_error("Vulkan output verification unavailable");
            sc.imageUsage|=VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            allocate(verification,width*height*(trial.historyTarget?16:8));
        }
        sc.clipped=VK_TRUE;
        check(vkCreateSwapchainKHR(dev,&sc,nullptr,&chain),"scRGB swapchain");
        check(vkGetSwapchainImagesKHR(dev,chain,&n,nullptr),"images");
        outputs.resize(n);
        std::vector<VkImage> images(n);
        check(vkGetSwapchainImagesKHR(dev,chain,&n,images.data()),"images");
        VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for(uint32_t i=0;i<n;i++) {
            auto& o=outputs[i];
            o.image=images[i];
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image=o.image; vi.viewType=VK_IMAGE_VIEW_TYPE_2D; vi.format=format;
            vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
            check(vkCreateImageView(dev,&vi,nullptr,&o.view),"output view");
            check(vkCreateSemaphore(dev,&sem,nullptr,&o.ready),"present semaphore");
        }
        VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,nullptr,
                                     VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,family};
        check(vkCreateCommandPool(dev,&pc,nullptr,&pool),"command pool");
        if(inputFamily!=queueFamily) {
            pc.queueFamilyIndex=inputFamily;
            check(vkCreateCommandPool(dev,&pc,nullptr,&inputPool),"input command pool");
        }
        VkDescriptorSetLayoutBinding bindings[7]{};
        if(trial.fieldBox){
            VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            info.flags=VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM;
            info.addressModeU=info.addressModeV=info.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            check(vkCreateSampler(dev,&info,nullptr,&boxSampler),"box sampler");
            bindings[6]={6,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
        }
        for(uint32_t j=0;j<6;j++)
            bindings[j]={j,j==5?VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                         1,shaderStages,nullptr};
#ifdef HEXEN_VK_TYPED
        bindings[1].descriptorType=bindings[2].descriptorType=VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
#endif
        if(trial.tiled) bindings[1].descriptorType=bindings[2].descriptorType=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        if(captureProxy) bindings[3].descriptorType=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        if(shared) bindings[0].descriptorType=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,nullptr,0,trial.fieldBox?7u:6u,bindings};
        check(vkCreateDescriptorSetLayout(dev,&sl,nullptr,&setLayout),"set layout");
        VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,15},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,3},{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,6},
                                      {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,6},{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,6}};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,nullptr,0,3,trial.fieldBox?5u:4u,sizes};
        if(trial.ring) {
            dp.maxSets=6;
            for(auto& size:sizes) size.descriptorCount=6*3;
            sizes[0].descriptorCount=6*4;
        }
        check(vkCreateDescriptorPool(dev,&dp,nullptr,&descriptors),"descriptors");
        VkPushConstantRange range{shaderStages,0,sizeof(Frame)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,nullptr,0,1,&setLayout,1,&range};
        check(vkCreatePipelineLayout(dev,&pl,nullptr,&layout),"pipeline layout");
#ifdef HEXEN_VK_PRIME
        if(captureProxy && trial.tiled) {
            compile(flow,"vkFlow",vkFlowCaptureTiled_spv);
        } else if(captureProxy) {
            compile(flow,"vkFlow",vkFlowCapture_spv);
        } else if(trial.tiled) {
            if(trial.fieldBox) compile(proxy,"main",boxProxy_spv);
            else compile(proxy,"vkProxy",vkProxyShared_spv);
            compile(flow,"vkFlow",vkFlowTiled_spv);
        } else
#endif
        {
            if(shared) compile(proxy,"vkProxy",vkProxyShared_spv);
            else compile(proxy,"vkProxy",vkProxy_spv);
            compile(flow,"vkFlow",vkFlow_spv);
        }
#ifdef HEXEN_VK_FRAGMENT
        graphics();
#else
        if(shared) compile(resolve,"vkResolve",vkResolveShared_spv);
        else compile(resolve,"vkResolve",vkResolve_spv);
#endif
        for(auto& s: slots) {
            VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,nullptr,descriptors,1,&setLayout};
            check(vkAllocateDescriptorSets(dev,&da,&s.set),"set");
            if(trial.ring) check(vkAllocateDescriptorSets(dev,&da,&s.proxySet),"proxy set");
            VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,nullptr,
                                            pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1};
            if(inputPool) ca.commandPool=inputPool;
            check(vkAllocateCommandBuffers(dev,&ca,&s.cmd),"command");
            ca.commandPool=pool;
            if(lane==3 && inputPool)
                check(vkAllocateCommandBuffers(dev,&ca,&s.graphicsProxy),"graphics proxy");
            check(vkAllocateCommandBuffers(dev,&ca,&s.post),"resolve command");
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,nullptr,VK_FENCE_CREATE_SIGNALED_BIT};
            check(vkCreateFence(dev,&fi,nullptr,&s.fence),"slot fence");
            check(vkCreateSemaphore(dev,&sem,nullptr,&s.available),"acquire semaphore");
            uint32_t bytes[]={w*h*8,gridBytes,gridBytes,uint32_t(std::max(a,x)*(b+y)*8),
                              uint32_t(((x+15)/16)*((y+15)/16)*8)};
            if(shared && !direct) openShared(s,allocator.Get(),device5.Get(),s.set,0,width,height);
            if(captureProxy) {
                openShared(s.grid,allocator.Get(),device5.Get(),s.set,3,trial.dxCompact?x:compactWidth,trial.dxCompact?y:compactHeight);
                if(trial.dxCompute) {
                    const auto k=int(&s-slots);
                    dxProxy.slot(k,s.grid.texture.Get());
                    s.dxData=dxProxy.slots[k].data;
                } else {
                    hr(d->CreateRenderTargetView(s.grid.input.Get(),nullptr,&s.target),"shared grid target");
                    D3D11_TEXTURE2D_DESC desc{};
                    desc.Width=compactWidth; desc.Height=compactHeight;
                    desc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
                    desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
                    desc.Usage=D3D11_USAGE_STAGING; desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
                    hr(d->CreateTexture2D(&desc,nullptr,&s.readback),"compact readback");
                    s.pixels.resize(bytes[3]);
                }
            }
            for(uint32_t k=shared?1:0;k<5;k++) {
                if(captureProxy && k==3) continue;
                if(bindings[k].descriptorType==VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) {
                    auto& buffer=s.data[k];
                    allocate(buffer,bytes[k],true);
                    VkBufferViewCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,nullptr,0,
                                              buffer.handle,format,0,bytes[k]};
                    check(vkCreateBufferView(dev,&ci,nullptr,&buffer.view),"grid view");
                    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,s.set,k,0,1,
                                            bindings[k].descriptorType,nullptr,nullptr,&buffer.view};
                    vkUpdateDescriptorSets(dev,1,&wr,0,nullptr);
                    continue;
                }
                if(hpm && k==4) allocate_tile(s.data[k],bytes[k]);
                else if(!trial.host || (k!=1 && k!=2)) allocate(s.data[k],bytes[k],false,k==3);
                if(trial.ring && (k==1 || k==2)) {
                    if(trial.tiled) makeTile(s.tiles[k-1],x,y);
                    continue;
                }
                VkDescriptorBufferInfo bi{s.data[k].handle,0,bytes[k]};
                VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,s.set,k,0,1,
                                        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,nullptr,&bi};
                vkUpdateDescriptorSets(dev,1,&wr,0,nullptr);
                if(s.proxySet && k==3) {
                    wr.dstSet=s.proxySet;
                    vkUpdateDescriptorSets(dev,1,&wr,0,nullptr);
                }
            }
        }
#ifdef HEXEN_VK_PRIME
        if(shadow) init_motion(pd,x,y,std::max(a,x),b);
        if(trial.warp) initWarp(pd,families[family].timestampValidBits);
        if(trial.historyTarget) graphics(true);
#endif
    }

    void* completed(int slot) override {
        auto& s=slots[slot];
        if(captureProxy)
            return s.proxyId && s.readable.load(std::memory_order_acquire)==s.proxyId ? (s.dxData?s.dxData:s.pixels.data()) : nullptr;
        if(s.proxyId) {
            if(observed.load(std::memory_order_acquire)>=s.proxyId) return s.data[3].mapped;
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,nullptr,0,1,&finishSem,&s.proxyId};
            auto ready=vkWaitSemaphores(dev,&wi,0);
            if(ready==VK_TIMEOUT) return nullptr;
            check(ready,"proxy wait");
        } else {
            auto status=vkGetFenceStatus(dev,s.fence);
            if(status==VK_NOT_READY) return nullptr;
            check(status,"proxy readiness");
        }
        return s.data[3].mapped;
    }
    int capture(ID3D11Texture2D* input,int x,int y,const ReferenceSlots* reference,const MakeGrid& makeGrid) override {
#ifdef HEXEN_VK_PRIME
        if(trial.warp) warp.arrival=steadyMs();
#endif
        int next=(index+1)%3;
        // A readable proxy does not authorize recycling its frame resources.
        if(trial.scan) retireLeases(false);
        for(int offset=0;;++offset) {
            if(offset>=(trial.scan?3:1)) return -1;
            next=(index+1+offset)%3;
            if(trial.scan && std::any_of(leases.begin(),leases.end(),
                    [next](const auto& lease){return lease.slot==next;})) continue;
            auto ready=vkGetFenceStatus(dev,slots[next].fence);
            if(ready==VK_NOT_READY) continue;
            check(ready,"slot retirement");
            if(observer.joinable()) {
                std::lock_guard<std::mutex> guard(lock);
                if(observerError) std::rethrow_exception(observerError);
                if(reading==next) continue;
                ticket[next]=0;
            }
            if(offset) ++direct->scanned;
            break;
        }
        if(clocks) collectTimes(next);
#ifdef HEXEN_VK_PRIME
        if(shadow) collect_motion(next);
#endif
        if(direct) {
            if(!trial.scan) retireLeases(false);
            for(const auto& lease:leases)
                if(lease.slot==next) throw std::runtime_error("Slot still leased");
            bindWgc(input,slots[next],x,y);
        }
        slots[next].proxyId=0;
        if(trial.ring) slots[next].pair=-1;
        D3D11_BOX box{UINT(x),UINT(y),0,UINT(x)+width,UINT(y)+height,1};
        // Keep the independent reference and shared copy on the same side
        // of the capture fence. Never issue a second WGC read after Signal.
        if(reference)
            context->CopySubresourceRegion((*reference)[next],0,0,0,0,input,0,&box);
        if(shared) {
            if(trial.dxCompute) {
                auto& s=slots[next];
                if(trial.dxTime) { dxProxy.collect(next); dxProxy.slots[next].signal=submitTime(); }
                hr(ctx4->Signal(dxProxy.input.Get(),++sequence),"capture ready for DX12");
                context->Flush();
                dxProxy.submit(next,s.dxSource.Get(),s.grid.texture.Get(),x,y,inputWhite,sequence);
                return index=next;
            }
            if(captureProxy) {
                auto& s=slots[next];
                makeGrid(s.target.Get(),s.grid.input.Get());
                context->CopyResource(s.readback.Get(),s.grid.input.Get());
                // Odd values release only the CPU snapshot. The graphics queue
                // must always wait for the subsequent full-source signal.
                if(captureSplit) hr(ctx4->Signal(captured.Get(),++sequence),"signal compact input");
            }
            if(!direct) context->CopySubresourceRegion(slots[next].input.Get(),0,0,0,0,input,0,&box);
            if(clocks && direct) signalTime=submitTime();
            hr(ctx4->Signal(captured.Get(),++sequence),"signal WGC");
            context->Flush();
            return index=next;
        }
        context->CopySubresourceRegion(staging.Get(),0,0,0,0,input,0,&box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped),"map capture");
        auto dst=static_cast<char*>(slots[next].data[0].mapped);
        if(mapped.RowPitch==width*8) memcpy(dst,mapped.pData,size_t(width)*height*8);
        else for(uint32_t i=0;i<height;i++)
            memcpy(dst+i*width*8,static_cast<char*>(mapped.pData)+i*mapped.RowPitch,width*8);
        context->Unmap(staging.Get(),0);
        return index=next;
    }
    int packed=-1;
    bool upload=false;
    void makeTile(SharedImage& t,uint32_t w,uint32_t h,VkImageUsageFlags usage=0,
                  VkFormat format=VK_FORMAT_R16G16B16A16_SFLOAT) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType=VK_IMAGE_TYPE_2D;
        ci.format=format;
        ci.extent={w,h,1};
        ci.arrayLayers=ci.mipLevels=1;
        ci.samples=VK_SAMPLE_COUNT_1_BIT;
        ci.tiling=VK_IMAGE_TILING_OPTIMAL;
        ci.usage=usage?usage:VK_IMAGE_USAGE_SAMPLED_BIT|(trial.host?VK_IMAGE_USAGE_HOST_TRANSFER_BIT:VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        check(vkCreateImage(dev,&ci,nullptr,&t.image),"grid image");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(dev,t.image,&req);
        auto types=req.memoryTypeBits;
        for(uint32_t i=0;i<memory.memoryTypeCount;++i)
            if(!(memory.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) types&=~(1u<<i);
        if(!types) throw std::runtime_error("Device-local grid unavailable");
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,nullptr,t.image};
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&dedicated,req.size,uint32_t(__builtin_ctz(types))};
        check(vkAllocateMemory(dev,&ai,nullptr,&t.external),"grid memory");
        check(vkBindImageMemory(dev,t.image,t.external,0),"grid bind");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image=t.image; vi.viewType=VK_IMAGE_VIEW_TYPE_2D; vi.format=ci.format;
        vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        check(vkCreateImageView(dev,&vi,nullptr,&t.view),"grid view");
    }
    void bindPair(VkCommandBuffer cmd,Slot& s) {
        // Only the post descriptor set changes here. The already-submitted
        // proxy reads its own immutable descriptors at bindings 0 and 3.
        s.pair=packed<0?0:packed;
        auto& pair=slots[s.pair];
        if(params.action && !freshPair) ++direct->gridReuse;
        freshPair=false;
        VkImageMemoryBarrier edges[2]{};
        VkDescriptorImageInfo views[2]{};
        VkDescriptorBufferInfo buffers[2]{};
        VkWriteDescriptorSet writes[2]{};
        for(uint32_t k=0;k<2;++k) {
            writes[k]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,s.set,k+1,0,1};
            if(trial.tiled) {
                views[k]={VK_NULL_HANDLE,pair.tiles[k].view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                writes[k].descriptorType=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                writes[k].pImageInfo=&views[k];
                edges[k]={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,nullptr,0,VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,pair.tiles[k].image,
                    {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
            } else {
                buffers[k]={pair.data[k+1].handle,0,gridBytes};
                writes[k].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[k].pBufferInfo=&buffers[k];
            }
        }
        vkUpdateDescriptorSets(dev,2,writes,0,nullptr);
        if(!trial.tiled || (pair.initialized && !upload)) return;
        if(trial.host) {
            // The ring guarantees all GPU readers of this pair have retired.
            // Reuse LiveHybrid's CPU packing scratch. No staging VkBuffer.
            const auto start=steadyMs();
            for(int k=0;k<2;++k) {
                if(!pair.initialized) {
                    VkHostImageLayoutTransitionInfo change{VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO,
                        nullptr,pair.tiles[k].image,VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,edges[k].subresourceRange};
                    check(hostTransition(dev,1,&change),"initialize host grid");
                }
                if(upload) {
                    VkMemoryToImageCopy region{VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY};
                    region.pHostPointer=k?scratch.edit:scratch.guide;
                    region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
                    region.imageExtent={uint32_t(params.gridW),uint32_t(params.gridH),1};
                    VkCopyMemoryToImageInfo copy{VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,nullptr,0,
                        pair.tiles[k].image,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,1,&region};
                    check(hostUpload(dev,&copy),"upload tiled grid from host");
                }
            }
            direct->hostCopyMs+=steadyMs()-start;
            direct->gridUpload+=upload;
            upload=false;
            pair.initialized=true;
            return;
        }
        // No previous use remains when rewriting. The first passthrough
        // draw still needs valid descriptor layouts even with action off.
        if(upload) {
            vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0,0,nullptr,0,nullptr,2,edges);
            VkBufferImageCopy region{};
            region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
            region.imageExtent={uint32_t(params.gridW),uint32_t(params.gridH),1};
            for(int k=0;k<2;++k)
                vkCmdCopyBufferToImage(cmd,pair.data[k+1].handle,edges[k].image,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
            ++direct->gridUpload;
        }
        for(auto& edge:edges) {
            if(upload) edge.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            edge.srcAccessMask=upload?VK_ACCESS_TRANSFER_WRITE_BIT:0;
            edge.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            edge.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
        }
        vkCmdPipelineBarrier(cmd,upload?VK_PIPELINE_STAGE_TRANSFER_BIT:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             readers,0,0,nullptr,0,nullptr,2,edges);
        upload=false;
        pair.initialized=true;
    }
    bool freshPair=false;
    Grids pack_target(uint64_t version,Grids cpu) override {
        // The early proxy only reads the capture and writes buffer 3.
        // These coherent grids are first read on the later draw submission.
        packed=index;
        if(trial.ring) {
            // Up to two other slots can still reference a grid. Never
            // overwrite one even when the slot that packed it has retired.
            bool used[3]{};
            for(auto& other:slots) if(other.pair>=0) used[other.pair]=true;
            packed=0;
            while(packed<3 && used[packed]) ++packed;
            if(packed==3) throw std::runtime_error("No free immutable correction pair");
            ++direct->gridWrites;
            freshPair=true;
            upload=trial.tiled;
        }
        auto& s=slots[packed];
        s.version=version;
        if(trial.host) return scratch=cpu;
        return {s.data[1].mapped,s.data[2].mapped};
    }
    void render(Frame f,const void* guide,const void* edit,uint64_t version) override {
        auto& s=slots[index];
#ifdef HEXEN_VK_TYPED
        // Same positive integer fit as the shared shader, once per frame.
        int x=std::min(f.gridW,(f.width*f.gridH+f.height/2)/f.height);
        int y=std::min(f.gridH,(f.height*f.gridW+f.width/2)/f.width);
        f.pad[1]=x|(y<<16);
#endif
        if(direct) {f.left=s.left;f.top=s.top;}
        if(trial.dxCompact) f.rounded|=2;
        params=f;
        if(trial.ring) {
            if(f.action && (packed<0 || slots[packed].version!=version))
                throw std::runtime_error("Missing shared Vulkan grid");
            return;
        }
        if(f.action && s.version!=version) {
            // A repeated edit may refer to the latest complete grid in a
            // different slot. Both host and GPU are only reading that slot.
            if(packed>=0) {
                const auto& latest=slots[packed];
                if(packed==index || latest.version!=version)
                    throw std::runtime_error("Invalid cached Vulkan correction");
                guide=latest.data[1].mapped;
                edit=latest.data[2].mapped;
            }
            memcpy(s.data[1].mapped,guide,gridBytes);
            memcpy(s.data[2].mapped,edit,gridBytes);
            s.version=version;
        }
    }

    const void* checked_box_grid() override {
        if(!trial.fieldBox || !verification.mapped || !params.pad[0] ||
           vkGetFenceStatus(dev,slots[index].fence)!=VK_SUCCESS || !slots[index].data[3].mapped)
            throw std::runtime_error("No completed diagnostic box grid");
        return slots[index].data[3].mapped;
    }
    const void* checked_output() override {
        if(!verification.mapped || !params.pad[0]) throw std::runtime_error("No diagnostic frame");
        // The diagnostic path adds two full-frame copies across APIs under
        // load. Only this offline parity read may wait beyond the live limit.
        check(vkWaitForFences(dev,1,&slots[index].fence,VK_TRUE,1000000000),"diagnostic readback");
#ifdef HEXEN_VK_PRIME
        if(checkingHistory) {
            const size_t bytes=size_t(width)*height*8;
            if(std::memcmp(verification.mapped,static_cast<const char*>(verification.mapped)+bytes,bytes)!=0)
                throw std::runtime_error("History differs from the real HDR output");
            ++direct->historyChecks;
        }
#endif
        return verification.mapped;
    }

    VkFence previousDraw{};
    int previousDrawSlot=-1;
    hexen::VkPresentSchedule schedule;
    Nt phaseTimer;
    static double steadyMs() {
        return std::chrono::duration<double,std::milli>(Stage::Clock::now().time_since_epoch()).count();
    }
    uint64_t admitted=UINT64_MAX;
    bool beforeCapture() override {
        const auto start=steadyMs();
        if(refreshClock) schedule.input(start);
        const auto limit=trial.one?1u:2u;
        if(presentId>=limit) {
            auto status=vkWaitForPresentKHR(dev,chain,presentId-limit+1,250000000);
            if(status==VK_ERROR_OUT_OF_DATE_KHR) return false;
            if(status!=VK_SUBOPTIMAL_KHR) check(status,"pre-capture display wait");
        }
        // Restore pool credits before any optional sleep. The display ID
        // does not guarantee that all GPU access to a WGC image is over.
        retireLeases(false);
        admitted=presentId;
        if(refreshClock) meterPresentation(start);
        ++direct->gates;
        direct->gateMs+=steadyMs()-start;
        return true;
    }
    void meterPresentation(double wakeTime) {
        const auto start=steadyMs();
        if(refreshClock && (!schedule.sampled || start-schedule.sampled>=125)) {
            double interval=0,remaining=0;
            if(!refreshClock(interval,remaining)) interval=0;
            schedule.clock(steadyMs(),interval,remaining);
            if(schedule.refresh>0) {
                ++direct->clocks;
                direct->refreshMs=schedule.refresh;
            } else ++direct->clockMiss;
        }
        if(trial.forecast) schedule.credit(start-wakeTime);
        if(trial.pulse || trial.forecast) {
            if(!previousDraw) return;
            const auto before=steadyMs();
            const auto delay=trial.forecast?schedule.forecast(wakeTime,before):schedule.pulse(wakeTime,before);
            if(!delay) return;
            ++direct->opportunities;
            // A completed draw cancels the optional delay immediately.
            // The ordinary slot retirement fence is still mandatory.
            const auto status=vkGetFenceStatus(dev,previousDraw);
            if(status!=VK_NOT_READY) { check(status,"prior draw status"); return; }
            const auto remain=before+delay-steadyMs();
            if(remain<=0) return;
            ++direct->busy;
            ++direct->synced;
            const auto result=vkWaitForFences(dev,1,&previousDraw,VK_TRUE,uint64_t(remain*1e6));
            if(result==VK_TIMEOUT) ++direct->timedOut;
            else check(result,"refresh-limited admission");
            const auto spent=steadyMs()-before;
            direct->waited+=spent;
            direct->late+=spent>delay+.5;
            retireLeases(false);
            return;
        }
        const double budget=schedule.budget(start);
        if(budget<.35 || !previousDraw) return;
        ++direct->opportunities;
        const auto deadline=start+budget;
        if(predictPresent) {
            const auto status=vkGetFenceStatus(dev,previousDraw);
            if(status==VK_NOT_READY) {
                const auto before=steadyMs();
                if(before>=deadline) return;
                ++direct->busy;
                auto r=vkWaitForFences(dev,1,&previousDraw,VK_TRUE,uint64_t((deadline-before)*1e6));
                direct->waited+=steadyMs()-before;
                if(r==VK_TIMEOUT) ++direct->timedOut;
                else check(r,"predict previous draw");
            } else check(status,"predict draw status");
        }
        if(refreshClock) {
            const auto before=steadyMs();
            const double delay=schedule.align(before,deadline);
            if(delay>0) {
                // A one-shot timer, never a busy loop. No wait on an
                // acquired swapchain image or on a neural worker.
                if(!phaseTimer.value)
                    phaseTimer.value=CreateWaitableTimerExW(nullptr,nullptr,0x2,TIMER_MODIFY_STATE|SYNCHRONIZE);
                LARGE_INTEGER due{};
                due.QuadPart=-LONGLONG(delay*10000.);
                if(!phaseTimer.value || !SetWaitableTimer(phaseTimer.value,&due,0,nullptr,nullptr,FALSE))
                    throw std::runtime_error("Vulkan refresh timer unavailable");
                const auto result=WaitForSingleObject(phaseTimer.value,DWORD(std::ceil(delay)));
                if(result==WAIT_TIMEOUT) CancelWaitableTimer(phaseTimer.value);
                else if(result!=WAIT_OBJECT_0) throw std::runtime_error("Vulkan refresh wait failed");
                ++direct->synced;
                direct->slept+=steadyMs()-before;
            }
        }
        direct->late+=steadyMs()>deadline+.5;
    }
    Stage::Clock::time_point lastPick{};
    double lastWait=0;
    bool present(HANDLE wake,Pickup pickup,Select select,Pacing* budget,bool batch) override {
        const bool metered=predictPresent || bool(refreshClock);
        if(metered && !trial.pre) schedule.input(steadyMs());
        if(pickup && !wake) throw std::runtime_error("No proxy wake");
        auto& s=slots[index];
        // Never retain a swapchain image while waiting for WGC or the NPU.
        constexpr uint64_t timeout=250000000;
        auto mark=Stage::Clock::now();
        uint32_t i{};
        auto acquire=[&]() {
            mark=Stage::Clock::now();
            const auto limitDepth=trial.one?1u:captureAhead?2u:depth;
            if(presentId>=limitDepth && (!trial.pre || admitted!=presentId)) {
                const auto since=std::chrono::duration<double,std::milli>(mark-lastPick).count();
                const uint64_t limit=budget?hexen::VkSelectionBudget::timeout(presentId,since,lastWait):timeout;
                if(limit<timeout) ++budget->bounded;
                auto r=vkWaitForPresentKHR(dev,chain,displayId-limitDepth+1,limit);
                if(r==VK_TIMEOUT && limit<timeout) {
                    // A late Windows display acknowledgement is distinct from
                    // an unfinished GPU draw. Only borrow on the former in trim.
                    if(budget->trim) {
                        const auto status=vkGetFenceStatus(dev,previousDraw);
                        if(status==VK_NOT_READY) {
                            ++budget->gpu_busy;
                            r=vkWaitForPresentKHR(dev,chain,presentId,timeout-limit);
                            if(r==VK_ERROR_OUT_OF_DATE_KHR) return false;
                            check(r,"Vulkan busy draw wait");
                        } else check(status,"Vulkan previous draw");
                    }
                }
                if(r==VK_TIMEOUT && limit<timeout) {
                    // This is the only path that may carry a second outstanding
                    // present. Do not assume a timeout retired either image.
                    ++budget->borrowed;
                    r=vkWaitForPresentKHR(dev,chain,presentId-1,0);
                    if(r==VK_TIMEOUT) {
                        ++budget->forced;
                        r=vkWaitForPresentKHR(dev,chain,presentId-1,timeout-limit);
                    }
                }
                if(r==VK_ERROR_OUT_OF_DATE_KHR) return false;
                check(r,"Vulkan display wait");
            }
            if(budget) lastWait=std::chrono::duration<double,std::milli>(Stage::Clock::now()-mark).count();
            // Keep mandatory depth-two retirement intact. Only meter the
            // second slot, before acquiring an image and selecting an edit.
            if(metered && !trial.pre) meterPresentation(steadyMs());
            pacing.lap(mark);
            auto result=vkAcquireNextImageKHR(dev,chain,timeout,s.available,VK_NULL_HANDLE,&i);
            if(result==VK_ERROR_OUT_OF_DATE_KHR) return false;
            if(result!=VK_SUBOPTIMAL_KHR) check(result,"acquire");
            acquisition.lap(mark);
            return true;
        };
#ifdef HEXEN_VK_PRIME
        const bool prime=wake && shared && !captureProxy;
#else
        constexpr bool prime=false;
#endif
        if(batch && (!select || lane || !pickup || budget)) throw std::runtime_error("Batch requires shared independent pickup");
        if(budget && (!select || depth!=1)) throw std::runtime_error("Bounded pacing requires prime selection");
        if(select && !prime && !captureProxy) throw std::runtime_error("Late selection requires the early shared proxy");
        if(lane && !prime) throw std::runtime_error("Missing early input queue");
        if(captureProxy) {
            if(!wake || !pickup || !select) throw std::runtime_error("Missing capture worker");
            s.proxyId=sequence-uint64_t(captureSplit);
            notify(wake,s.proxyId,std::move(pickup));
        }
        if(!prime && !acquire()) return false;
        if(captureProxy && metered) schedule.lastPick=steadyMs();
        if(captureProxy && !select()) return false;
#ifndef HEXEN_VK_FRAGMENT
        auto& o=outputs.at(i);
        VkDescriptorImageInfo info{VK_NULL_HANDLE,o.view,VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,s.set,5,0,1,
                                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,&info};
        vkUpdateDescriptorSets(dev,1,&wr,0,nullptr);
#endif
        // Pin this submission pair even if the late callback chooses a new
        // schedule for the following frame. The command pools are per family.
        const int active=lane==3?routing.current:lane;
        const bool transfer=active==2;
        const auto family=transfer?inputFamily:queueFamily;
        const auto proxyQueue=active==0?queue:active==1 && lane==3?secondQueue:inputQueue;
        const bool foldProxy=prime && !captureProxy && !batch && active==0 &&
                             (trial.piggybackProxy || (trial.demandProxy && proxyNeeded && !proxyNeeded()));
        // A fresh triple cannot be formed from fewer than two earlier draws.
        // Avoid recording even the two timestamp writes while history refills.
#ifdef HEXEN_VK_PRIME
        const bool timeDraw=trial.warpDraw && warp.valid>=2 && prime && !batch && !foldProxy;
#else
        constexpr bool timeDraw=false;
#endif
        auto cmd=(!transfer && s.graphicsProxy)?s.graphicsProxy:s.cmd;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        if(!prime) barrier.image=outputs.at(i).image;
        barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        barrier.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED; barrier.newLayout=outputLayout;
        barrier.dstAccessMask=outputAccess;
        constexpr auto compute=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        VkImageMemoryBarrier handoff{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        if(shared) {
            handoff.image=direct?s.borrowed:s.image; handoff.subresourceRange=barrier.subresourceRange;
            handoff.oldLayout=handoff.newLayout=VK_IMAGE_LAYOUT_GENERAL;
            handoff.srcQueueFamilyIndex=VK_QUEUE_FAMILY_EXTERNAL;
            handoff.dstQueueFamilyIndex=family;
            handoff.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
        }
        auto dispatch=[&](VkPipeline pass,int w,int h){
            vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pass);
            vkCmdDispatch(cmd,(w+7)/8,(h+7)/8,1);
        };
        auto dependency=[&]{
            VkMemoryBarrier mem{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT};
            vkCmdPipelineBarrier(cmd,compute,readers,0,1,&mem,0,nullptr,0,nullptr);
        };
        if(foldProxy) {
            if(!acquire()) return false;
            if(budget) lastPick=Stage::Clock::now();
            if(metered) schedule.lastPick=steadyMs();
            if(select && !select()) return false;
            barrier.image=outputs.at(i).image;
            cmd=s.post;
            check(vkResetCommandBuffer(cmd,0),"reset folded");
            check(vkBeginCommandBuffer(cmd,&begin),"begin folded");
            if(clocks) {
                startTimes(cmd);
                vkCmdResetQueryPool(cmd,queryPool,index*4+2,2);
            }
            if(shared)
                vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,readers,0,0,nullptr,0,nullptr,1,&handoff);
            if(trial.ring) bindPair(cmd,s);
            vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&s.set,0,nullptr);
            vkCmdPushConstants(cmd,layout,shaderStages,0,sizeof(Frame),&params);
            dispatch(proxy,std::max(params.firstW,params.gridW),params.firstH+params.gridH);
            if(clocks) vkCmdWriteTimestamp(cmd,compute,queryPool,index*4+1);
            VkMemoryBarrier cpuAndGpu{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,
                                      VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_HOST_READ_BIT};
            vkCmdPipelineBarrier(cmd,compute,readers|VK_PIPELINE_STAGE_HOST_BIT,0,1,&cpuAndGpu,0,nullptr,0,nullptr);
            if(clocks) vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,queryPool,index*4+2);
        } else {
        check(vkResetCommandBuffer(cmd,0),"reset");
        check(vkBeginCommandBuffer(cmd,&begin),"begin");
        if(clocks) startTimes(cmd);
#ifndef HEXEN_VK_FRAGMENT
        vkCmdPipelineBarrier(cmd,writer,writer,0,0,nullptr,0,nullptr,1,&barrier);
#endif
        if(shared) {
            VkImageMemoryBarrier imports[]={handoff,handoff};
            imports[1].image=s.grid.image;
            vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,transfer?compute:readers,0,0,nullptr,0,nullptr,
                                 captureProxy?2:1,imports);
        }
        const auto inputSet=trial.ring?s.proxySet:s.set;
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&inputSet,0,nullptr);
        vkCmdPushConstants(cmd,layout,shaderStages,0,sizeof(Frame),&params);
        if(!captureProxy) dispatch(proxy,std::max(params.firstW,params.gridW),params.firstH+params.gridH);
        // Make the compact buffer visible while final reconstruction is still
        // pending. Use the same queue, with a distinct signal for proxy reads.
        if(wake && !captureProxy) {
            VkMemoryBarrier cpu{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_HOST_READ_BIT};
            vkCmdPipelineBarrier(cmd,compute,VK_PIPELINE_STAGE_HOST_BIT,0,1,&cpu,0,nullptr,0,nullptr);
            if(transfer) {
                // Transfer the shared source from compute to graphics. The
                // compact buffer is concurrent and ordered by finishSem.
                auto release=handoff;
                release.srcQueueFamilyIndex=inputFamily;
                release.dstQueueFamilyIndex=queueFamily;
                release.srcAccessMask=VK_ACCESS_SHADER_READ_BIT;
                release.dstAccessMask=0;
                vkCmdPipelineBarrier(cmd,compute,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                     0,0,nullptr,0,nullptr,1,&release);
            }
            if(clocks) vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queryPool,index*4+1);
            check(vkEndCommandBuffer(cmd),"end proxy");
            if(prime) {
                // This pass only touches the imported frame and compact proxy.
                // The slot and the descriptor set stay live through the final
                // fence. An out-of-date surface tears down after device idle.
                const auto id=presentId+1;
                // Signals from different queues must still advance in order.
                // Only a queue transition depends on the preceding proxy.
                const bool switching=previousLane>=0 && previousLane!=active;
                bool skip_cap_sem=false;
                if(trial.skipReadySem && direct) {
                    auto value=captured->GetCompletedValue();
                    if(value==UINT64_MAX) throw std::runtime_error("Capture device lost");
                    skip_cap_sem=value>=sequence;
                }
                const uint32_t n=uint32_t(!skip_cap_sem)+uint32_t(switching);
                const VkPipelineStageFlags masks[]={VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
                VkSemaphore dependencies[2]{};
                uint64_t values[2]{};
                uint32_t dep_i=0;
                if(!skip_cap_sem) { dependencies[dep_i]=captureSem; values[dep_i]=sequence; ++dep_i; }
                if(switching) { dependencies[dep_i]=finishSem; values[dep_i]=presentId; ++dep_i; }
                VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                                       nullptr,n,n?values:nullptr,1,&id};
                VkSubmitInfo early{VK_STRUCTURE_TYPE_SUBMIT_INFO,&timeline,n,n?dependencies:nullptr,n?masks:nullptr,1,
                                   &cmd,1,&finishSem};
                if(batch) {
                    // The retired slot still holds the previous proxy. Until the
                    // paired submit signals this new ID, completed() must refuse it.
                    s.proxyId=id;
                } else {
                    Probe probe{id,signalTime,signalTime,0};
                    if(direct && skip_cap_sem) ++direct->semSkipped;
                    if(clocks && direct) {
                        if(sequence!=id) throw std::runtime_error("Unexpected capture fence ID");
                        auto at=submitTime();
                        auto value=captured->GetCompletedValue();
                        if(value==UINT64_MAX) throw std::runtime_error("Capture device lost");
                        if(value>=sequence) probe.ready=submitTime();
                        else probe.pending=at;
                    }
                    if(clocks) samples[index].proxy=submitTime();
                    check(vkQueueSubmit(proxyQueue,1,&early,VK_NULL_HANDLE),"early proxy");
                    if(direct) {
                        ++direct->lanes[active];
                        ++direct->proxyEarly;
                        direct->switches+=switching;
                    }
                    if(clocks && direct && id<=90000) {
                        {
                            std::lock_guard<std::mutex> guard(probeLock);
                            probes.push_back(probe);
                        }
                        probeWake.notify_one();
                    }
                    previousLane=active;
                    if(pickup) {
                        s.proxyId=id;
                        notify(wake,id,std::move(pickup));
                    }
                }
                if(!acquire()) return false;
                if(budget) lastPick=Stage::Clock::now();
                if(metered) schedule.lastPick=steadyMs();
                if(select && !select()) return false;
                barrier.image=outputs.at(i).image;
            }
            cmd=s.post;
            check(vkResetCommandBuffer(cmd,0),"reset resolve");
            check(vkBeginCommandBuffer(cmd,&begin),"begin resolve");
            if(clocks || timeDraw) {
                vkCmdResetQueryPool(cmd,queryPool,index*4+2,2);
                vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,queryPool,index*4+2);
            }
            if(transfer) {
                auto acquireSource=handoff;
                acquireSource.srcQueueFamilyIndex=inputFamily;
                acquireSource.dstQueueFamilyIndex=queueFamily;
                vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,readers,
                                     0,0,nullptr,0,nullptr,1,&acquireSource);
                handoff.dstQueueFamilyIndex=queueFamily;
            }
            if(trial.ring) bindPair(cmd,s);
            vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&s.set,0,nullptr);
            vkCmdPushConstants(cmd,layout,shaderStages,0,sizeof(Frame),&params);
        }
        }
        if(hpm) {
            VkTileMemoryBindInfoQCOM tile{VK_STRUCTURE_TYPE_TILE_MEMORY_BIND_INFO_QCOM,nullptr,s.data[4].mem};
            bindTile(cmd,&tile);
        }
        if(captureProxy && trial.ring) {
            bindPair(cmd,s);
            vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&s.set,0,nullptr);
        }
        // Only the cross-queue consumer has an explicit finishSem wait.
        // Same-queue submission order alone does not make proxy writes visible.
        if((params.action || (params.regional&4)) && !captureProxy && !foldProxy && !(trial.lean && prime && active && !batch)) dependency();
        if(params.regional&4) {
            dispatch(flow,(params.gridW+15)/16,(params.gridH+15)/16);
            if(trial.lean) {
                VkBufferMemoryBarrier edge{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,nullptr,
                    VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT,VK_QUEUE_FAMILY_IGNORED,
                    VK_QUEUE_FAMILY_IGNORED,s.data[4].handle,0,VK_WHOLE_SIZE};
                vkCmdPipelineBarrier(cmd,compute,readers,0,0,nullptr,1,&edge,0,nullptr);
            } else dependency();
#ifdef HEXEN_VK_PRIME
            if(shadow) record_motion(cmd);
#endif
        }
#ifdef HEXEN_VK_PRIME
        const bool history=trial.warp && wantHistory();
        if(history && trial.warpCapture) captureWarpGuide(cmd);
#else
        constexpr bool history=false;
#endif
#ifdef HEXEN_VK_FRAGMENT
        auto& o=outputs.at(i);
        auto fb=o.framebuffer;
        const bool dual=history && trial.historyTarget;
#ifdef HEXEN_VK_PRIME
        checkingHistory=dual && params.pad[0];
        if(dual){
            fb=o.withHistory[warp.head];
            if(trial.warpPair) {
                warp.enhanced[warp.head]=params.action!=0;
                warpBarrier(cmd,warp.original[warp.head].image,VK_IMAGE_LAYOUT_UNDEFINED,outputLayout,
                            warpCompute|writer,outputAccess,writer,outputAccess);
            }
            warpBarrier(cmd,warp.real[warp.head].image,VK_IMAGE_LAYOUT_UNDEFINED,outputLayout,
                        warpCompute|writer,outputAccess,writer,outputAccess);
        }
#endif
        // Only the graphics pass touches the acquired image. Keep both
        // the color transition and its binary wait off the proxy submit.
        vkCmdPipelineBarrier(cmd,writer,writer,0,0,nullptr,0,nullptr,1,&barrier);
        VkRenderPassBeginInfo draw{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,nullptr,dual?historyPass:renderPass,fb,
                                   {{0,0},{width,height}}};
        if(elapsedPool) vkCmdResetQueryPool(cmd,elapsedPool,index,1);
        vkCmdBeginRenderPass(cmd,&draw,VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,dual?historyResolve:resolve);
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,0,1,&s.set,0,nullptr);
        if(elapsedPool) vkCmdBeginQuery(cmd,elapsedPool,index,0);
        vkCmdDraw(cmd,3,1,0,0);
        if(elapsedPool) vkCmdEndQuery(cmd,elapsedPool,index);
        vkCmdEndRenderPass(cmd);
#ifdef HEXEN_VK_PRIME
        if(dual) finishHistoryTarget(cmd);
#endif
#else
        dispatch(resolve,width,height);
#endif
        barrier.srcAccessMask=outputAccess;
        barrier.oldLayout=outputLayout;
        VkPipelineStageFlags stagesWritten=compute|writer;
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_HOST_READ_BIT};
        if(params.pad[0] || (history && !trial.historyTarget)) {
            barrier.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
            barrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            vkCmdPipelineBarrier(cmd,writer,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
            VkBufferImageCopy region{};
            region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
            region.imageExtent={width,height,1};
            if(params.pad[0]) vkCmdCopyImageToBuffer(cmd,o.image,barrier.newLayout,verification.handle,1,&region);
#ifdef HEXEN_VK_PRIME
            if(history && !trial.historyTarget) saveReal(cmd,o.image);
#endif
            barrier.srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
            barrier.oldLayout=barrier.newLayout;
            stagesWritten|=VK_PIPELINE_STAGE_TRANSFER_BIT;
            host.srcAccessMask|=VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        barrier.dstAccessMask=0;
        barrier.newLayout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        const bool hostRead=!trial.lean || params.pad[0] || shadow;
        vkCmdPipelineBarrier(cmd,stagesWritten,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT|(hostRead?VK_PIPELINE_STAGE_HOST_BIT:0),
                             0,hostRead?1:0,hostRead?&host:nullptr,0,nullptr,1,&barrier);
        if(shared) {
            std::swap(handoff.srcQueueFamilyIndex,handoff.dstQueueFamilyIndex);
            std::swap(handoff.srcAccessMask,handoff.dstAccessMask);
            VkImageMemoryBarrier exports[]={handoff,handoff};
            exports[1].image=s.grid.image;
            vkCmdPipelineBarrier(cmd,readers,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,
                                 captureProxy?2:1,exports);
        }
        if(clocks || timeDraw) vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queryPool,index*4+3);
        check(vkEndCommandBuffer(cmd),"end");
        VkPipelineStageFlags stages[]={writer,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
        VkSemaphore waits[]={s.available,captureSem},signals[]={o.ready,finishSem};
        const uint64_t in[]={0,sequence},out[]={0,presentId+1};
        const uint32_t count=shared?2:1;
        VkTimelineSemaphoreSubmitInfo ti{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,nullptr,count,in,2,out};
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO,&ti,count,waits,stages,1,&cmd,2,signals};
        check(vkResetFences(dev,1,&s.fence),"reset fence");
        if(foldProxy) {
            const auto id=presentId+1;
            bool skip_cap_sem=false;
            if(trial.skipReadySem && direct) {
                auto value=captured->GetCompletedValue();
                if(value==UINT64_MAX) throw std::runtime_error("Capture device lost");
                skip_cap_sem=value>=sequence;
            }
            const uint32_t waitCount=(shared && !skip_cap_sem)?2u:1u;
            ti.waitSemaphoreValueCount=waitCount;
            submit.waitSemaphoreCount=waitCount;
            Probe probe{id,signalTime,signalTime,0};
            if(direct && skip_cap_sem) ++direct->semSkipped;
            if(clocks && direct) {
                if(sequence!=id) throw std::runtime_error("Unexpected capture fence ID");
                auto at=submitTime();
                auto value=captured->GetCompletedValue();
                if(value==UINT64_MAX) throw std::runtime_error("Capture device lost");
                if(value>=sequence) probe.ready=submitTime();
                else probe.pending=at;
            }
            if(clocks) {
                const double tsub=submitTime();
                samples[index].proxy=samples[index].resolve=tsub;
                samples[index].id=id;
            }
            check(vkQueueSubmit(queue,1,&submit,s.fence),"folded resolve");
            if(direct) {
                ++direct->lanes[0];
                ++direct->proxyPiggybacked;
            }
            if(clocks && direct && id<=90000) {
                {
                    std::lock_guard<std::mutex> guard(probeLock);
                    probes.push_back(probe);
                }
                probeWake.notify_one();
            }
            previousLane=0;
            if(pickup) s.proxyId=id;
        } else if(prime && !batch) {
            // The final retirement fence must transitively cover both
            // queues. Never wait on the captured D3D fence a second time.
            const uint64_t done[]={0,presentId+1};
            if(active) {
                waits[1]=finishSem;
                ti.pWaitSemaphoreValues=done;
                ti.signalSemaphoreValueCount=1;
            } else submit.pNext=nullptr;
            submit.waitSemaphoreCount=active?2:1;
            submit.signalSemaphoreCount=1;
            if(clocks || timeDraw) samples[index].resolve=submitTime();
            check(vkQueueSubmit(queue,1,&submit,s.fence),"primed resolve");
            if(clocks) samples[index].id=presentId+1;
        } else if(wake && !captureProxy) {
            VkSubmitInfo halves[]={submit,submit};
            VkTimelineSemaphoreSubmitInfo proxyInfo=ti;
            proxyInfo.signalSemaphoreValueCount=1;
            proxyInfo.pSignalSemaphoreValues=out+1;
            halves[0].pNext=&proxyInfo;
            halves[0].pCommandBuffers=&s.cmd;
            halves[0].signalSemaphoreCount=1;
            halves[0].pSignalSemaphores=&finishSem;
#ifdef HEXEN_VK_FRAGMENT
            halves[0].waitSemaphoreCount=proxyInfo.waitSemaphoreValueCount=count-1;
            halves[0].pWaitSemaphores=waits+1;
            halves[0].pWaitDstStageMask=stages+1;
            proxyInfo.pWaitSemaphoreValues=in+1;
            halves[1].waitSemaphoreCount=1;
#else
            halves[1].waitSemaphoreCount=0;
#endif
            halves[1].signalSemaphoreCount=1;
            halves[1].pNext=nullptr;
            if(clocks) samples[index].proxy=samples[index].resolve=submitTime();
            check(vkQueueSubmit(queue,2,halves,s.fence),"split submit");
            if(direct) ++direct->lanes[0];
            if(clocks) samples[index].id=presentId+1;
        } else {
            if(captureProxy) submit.signalSemaphoreCount=ti.signalSemaphoreValueCount=1;
            check(vkQueueSubmit(queue,1,&submit,s.fence),"submit");
        }
        if(trial.warpDraw) previousDrawSlot=timeDraw?index:-1;
        previousDraw=s.fence;
        if(direct) ++direct->frames;
        ++presentId;
        if(wake && (batch || foldProxy || !s.proxyId)) {
            s.proxyId=presentId;
            notify(wake,presentId,std::move(pickup));
        }
        ++displayId;
        VkPresentIdKHR id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR,nullptr,1,&displayId};
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,&id,1,&o.ready,1,&chain,&i};
        submission.lap(mark);
        auto result=vkQueuePresentKHR(queue,&pi);
        presentation.lap(mark);
        if(direct) retireLeases(false);
        if(result==VK_ERROR_OUT_OF_DATE_KHR) return false;
        if(result!=VK_SUBOPTIMAL_KHR) check(result,"present");
        return true;
    }
};
} // namespace
std::unique_ptr<AsyncVk> make_async_vk(HWND wnd,ID3D11Device* device,int w,int h,int a,int b,int x,int y,bool shared,bool verify,int lane,bool hpm,AsyncVk::Shadow shadow,AsyncVk::ShadowStats& stats,AsyncVk::Clocks* clocks,bool captureProxy,bool captureAhead,AsyncVk::DirectStats* direct,AsyncVk::Trial trial) {
    auto renderer=std::make_unique<Renderer>();
    renderer->trial=trial;
    renderer->direct=direct;
    renderer->captureProxy=captureProxy;
    renderer->captureAhead=captureAhead;
    renderer->lane=lane;
    renderer->hpm=hpm;
#ifndef HEXEN_VK_PRIME
    if(shadow || captureProxy || trial.warp) throw std::runtime_error("Capture proxy and shadow motion require the prime renderer");
#endif
    renderer->shadow=shadow;
    renderer->motionStats=&stats;
    renderer->clocks=clocks;
    renderer->shared=shared;
    renderer->init(wnd,device,w,h,a,b,x,y,verify);
    return renderer;
}
