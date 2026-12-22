// Generated, offscreen equivalent of gpu_pulse.cpp. Native Qualcomm Vulkan only.
// Reuses four command buffers, waiting for the last submission before replay.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>
#include "hexen_cooperative_vk.hpp"
#include "vk_priority_audit.hpp"
#include "producer_spv.hpp"
#include <vector>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <array>
#include <functional>

#define CHECK(call) do { VkResult r=(call); if(r!=VK_SUCCESS) throw std::runtime_error(std::string(#call)+" "+std::to_string(r)); } while(0)
#define FUNC(fn) auto fn=reinterpret_cast<PFN_##fn>(get(instance,#fn)); if(!fn) throw std::runtime_error(#fn)
static long long tick(){ LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
struct Cleanup {
    std::vector<std::function<void()>> release;
    ~Cleanup(){ while(!release.empty()){release.back()(); release.pop_back();} }
};
int main(int argc,char** argv) try {
    if ((argc!=3 && argc!=5) || std::string(argv[1])!="4") return 2;
    const std::string mode=argv[2];
    const std::string audit_path = (argc==5 && std::string(argv[3])=="--audit-json") ? std::string(argv[4]) : std::string();
    const bool async=mode.find("vk-async-")==0;
    if(!async && mode.find("vk-main-")!=0) return 2;
    auto policy=mode.substr(async?9:8);
    std::string prio_arg="default";
    for (const auto& sfx : {"-default","-low","-med","-high"}) {
        const size_t sl = std::strlen(sfx);
        if (policy.size() > sl && policy.compare(policy.size() - sl, sl, sfx) == 0) {
            prio_arg = std::string(sfx + 1);
            policy = policy.substr(0, policy.size() - sl);
            break;
        }
    }
    const bool binary=policy=="fence" || policy=="one-fence";
    const unsigned depth=policy=="two-deep"?2:policy=="four-deep"?4:1;
    const int group=policy=="pair"?2:(policy=="one" || policy=="one-fence" || depth>1)?1:4;
    if(!binary && group==4 && policy!="timeline") return 2;
    const auto prio_req = hexen::vk_audit::parse_global_priority(prio_arg);
    Cleanup life;
    auto dll=LoadLibraryExW(L"vulkan-1.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!dll) throw std::runtime_error("no native loader");
    auto get=reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll,"vkGetInstanceProcAddr"));
    if(!get) return 3;
    VkInstance instance{};
    auto vkEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t loader = VK_API_VERSION_1_2;
    if (vkEnumVer) vkEnumVer(&loader);
    FUNC(vkCreateInstance);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion=std::min(loader, uint32_t(VK_API_VERSION_1_4));
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo=&app;
    CHECK(vkCreateInstance(&ic,nullptr,&instance));
    FUNC(vkDestroyInstance);
    life.release.push_back([=]{vkDestroyInstance(instance,nullptr); FreeLibrary(dll);});
    FUNC(vkGetPhysicalDeviceFeatures2);
    FUNC(vkGetPhysicalDeviceMemoryProperties); FUNC(vkCreateDevice);
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 dx{};
    if(FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapters1(0,&adapter)) ||
       FAILED(adapter->GetDesc1(&dx))) throw std::runtime_error("DXGI adapter");
    auto sel_dev = hexen::vk_audit::select_native_qualcomm_device(
        instance, get, reinterpret_cast<const uint8_t*>(&dx.AdapterLuid));
    VkPhysicalDevice pd = sel_dev.pd;
    auto fam_sel = hexen::vk_audit::enumerate_and_select_family(instance, get, pd, sel_dev.api_version, async);
    const unsigned family = fam_sel.selected_family;
    VkPhysicalDeviceTimelineSemaphoreFeatures feature{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceFeatures2 support{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&feature};
    vkGetPhysicalDeviceFeatures2(pd,&support);
    if(!binary && !feature.timelineSemaphore) throw std::runtime_error("no timeline");
    hexen::vk_audit::PriorityChainState prio_chain;
    prio_chain.req = prio_req;
    std::vector<const char*> dev_exts;
    prio_chain.append_device_extensions(sel_dev.api_version, fam_sel, dev_exts);
    prio_chain.prepare_queue(fam_sel, 1);
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,binary?nullptr:&feature};
    dc.queueCreateInfoCount=1; dc.pQueueCreateInfos=&prio_chain.qci;
    dc.enabledExtensionCount=uint32_t(dev_exts.size()); dc.ppEnabledExtensionNames=dev_exts.data();
    VkDevice device{};
    VkResult dev_res = vkCreateDevice(pd,&dc,nullptr,&device);
    if (!audit_path.empty()) {
        std::FILE* af = std::fopen(audit_path.c_str(), "wb");
        if (af) {
            auto j = prio_chain.build_audit_json(sel_dev, fam_sel, async, 0, dev_res).dump(2) + "\n";
            std::fwrite(j.data(), 1, j.size(), af);
            std::fclose(af);
        }
    }
    CHECK(dev_res);
    FUNC(vkDestroyDevice); FUNC(vkDeviceWaitIdle);
    life.release.push_back([=]{vkDestroyDevice(device,nullptr);});
    FUNC(vkGetDeviceQueue); FUNC(vkCreateImage); FUNC(vkDestroyImage);
    FUNC(vkGetImageMemoryRequirements); FUNC(vkAllocateMemory); FUNC(vkFreeMemory); FUNC(vkBindImageMemory);
    FUNC(vkCreateImageView); FUNC(vkDestroyImageView);
    FUNC(vkCreateShaderModule); FUNC(vkDestroyShaderModule);
    FUNC(vkCreateDescriptorSetLayout); FUNC(vkDestroyDescriptorSetLayout);
    FUNC(vkCreatePipelineLayout); FUNC(vkDestroyPipelineLayout);
    FUNC(vkCreateComputePipelines); FUNC(vkDestroyPipeline);
    FUNC(vkCreateDescriptorPool); FUNC(vkDestroyDescriptorPool);
    FUNC(vkAllocateDescriptorSets); FUNC(vkUpdateDescriptorSets);
    FUNC(vkCreateCommandPool); FUNC(vkDestroyCommandPool); FUNC(vkAllocateCommandBuffers);
    FUNC(vkBeginCommandBuffer); FUNC(vkEndCommandBuffer); FUNC(vkCmdPipelineBarrier);
    FUNC(vkCmdBindPipeline); FUNC(vkCmdBindDescriptorSets); FUNC(vkCmdDispatch);
    FUNC(vkCreateSemaphore); FUNC(vkDestroySemaphore); FUNC(vkWaitSemaphores);
    FUNC(vkCreateFence); FUNC(vkDestroyFence); FUNC(vkResetFences); FUNC(vkWaitForFences);
    FUNC(vkQueueSubmit);
    VkQueue queue;
    vkGetDeviceQueue(device,family,0,&queue);
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType=VK_IMAGE_TYPE_2D; imageInfo.format=VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent={2048,2048,1};imageInfo.mipLevels=1;imageInfo.arrayLayers=1;
    imageInfo.samples=VK_SAMPLE_COUNT_1_BIT;imageInfo.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage image;
    CHECK(vkCreateImage(device,&imageInfo,nullptr,&image));
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(pd,&memory);
    auto allocate=[&](VkMemoryRequirements req,VkMemoryPropertyFlags flags){
        unsigned i=0;
        for(;i<memory.memoryTypeCount;++i) if((req.memoryTypeBits&(1u<<i)) &&
            (memory.memoryTypes[i].propertyFlags&flags)==flags) break;
        if(i==memory.memoryTypeCount) throw std::runtime_error("memory type");
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,nullptr,req.size,i};
        VkDeviceMemory mem;
        CHECK(vkAllocateMemory(device,&info,nullptr,&mem));
        life.release.push_back([=]{vkFreeMemory(device,mem,nullptr);});
        return mem;
    };
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device,image,&req);
    auto mem=allocate(req,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    life.release.push_back([=]{vkDestroyImage(device,image,nullptr);});
    CHECK(vkBindImageMemory(device,image,mem,0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image=image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=imageInfo.format;
    vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    VkImageView view;
    CHECK(vkCreateImageView(device,&vi,nullptr,&view));
    life.release.push_back([=]{vkDestroyImageView(device,view,nullptr);});
    VkDescriptorSetLayoutBinding binding{0,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1,VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,nullptr,0,1,&binding};
    VkDescriptorSetLayout layout;
    CHECK(vkCreateDescriptorSetLayout(device,&li,nullptr,&layout));
    life.release.push_back([=]{vkDestroyDescriptorSetLayout(device,layout,nullptr);});
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,nullptr,0,1,&layout};
    VkPipelineLayout pipelineLayout;
    CHECK(vkCreatePipelineLayout(device,&pi,nullptr,&pipelineLayout));
    life.release.push_back([=]{vkDestroyPipelineLayout(device,pipelineLayout,nullptr);});
    VkShaderModuleCreateInfo shader{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,nullptr,0,sizeof(kernel),kernel};
    VkShaderModule module;
    CHECK(vkCreateShaderModule(device,&shader,nullptr,&module));
    life.release.push_back([=]{vkDestroyShaderModule(device,module,nullptr);});
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.layout=pipelineLayout;
    pci.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,nullptr,0,VK_SHADER_STAGE_COMPUTE_BIT,module,"main"};
    VkPipeline pipeline;
    CHECK(vkCreateComputePipelines(device,VK_NULL_HANDLE,1,&pci,nullptr,&pipeline));
    life.release.push_back([=]{vkDestroyPipeline(device,pipeline,nullptr);});
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,1};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,nullptr,0,1,1,&size};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(device,&poolInfo,nullptr,&pool));
    life.release.push_back([=]{vkDestroyDescriptorPool(device,pool,nullptr);});
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,nullptr,pool,1,&layout};
    VkDescriptorSet set;
    CHECK(vkAllocateDescriptorSets(device,&ai,&set));
    VkDescriptorImageInfo desc{VK_NULL_HANDLE,view,VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet update{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,nullptr,set,0,0,1,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,&desc};
    vkUpdateDescriptorSets(device,1,&update,0,nullptr);
    VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,nullptr,0,family};
    VkCommandPool cmds;
    CHECK(vkCreateCommandPool(device,&ci,nullptr,&cmds));
    life.release.push_back([=]{vkDestroyCommandPool(device,cmds,nullptr);});
    VkCommandBuffer buffers[5];
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,nullptr,cmds,VK_COMMAND_BUFFER_LEVEL_PRIMARY,5};
    CHECK(vkAllocateCommandBuffers(device,&ca,buffers));
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    barrier.image=image;barrier.subresourceRange=vi.subresourceRange;
    barrier.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;barrier.newLayout=VK_IMAGE_LAYOUT_GENERAL;
    barrier.dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    constexpr auto cs=VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;
    for(unsigned i=0;i<4;++i){
        auto cmd=buffers[i];
        CHECK(vkBeginCommandBuffer(cmd,&begin));
        // Discard previous contents, but order overlapping writes across groups.
        vkCmdPipelineBarrier(cmd,cs,cs,0,0,nullptr,0,nullptr,1,&barrier);
        vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipelineLayout,0,1,&set,0,nullptr);
        vkCmdDispatch(cmd,256,256,1);
        CHECK(vkEndCommandBuffer(cmd));
    }
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(device,&fc,nullptr,&fence));
    life.release.push_back([=]{vkDestroyFence(device,fence,nullptr);});
    VkSemaphore semaphore{};
    if(!binary){
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,nullptr,VK_SEMAPHORE_TYPE_TIMELINE,0};
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,&type};
        CHECK(vkCreateSemaphore(device,&info,nullptr,&semaphore));
        life.release.push_back([=]{vkDestroySemaphore(device,semaphore,nullptr);});
    }
    life.release.push_back([=]{vkDeviceWaitIdle(device);});
    hexen::coop::Timeline throttle(device,semaphore,vkWaitSemaphores,depth);
    auto batch=[&](){
        for(int i=0;i<4;i+=group){
            VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            sub.commandBufferCount=group;sub.pCommandBuffers=buffers+i;
            if(binary){
                CHECK(vkResetFences(device,1,&fence));
                CHECK(vkQueueSubmit(queue,1,&sub,fence));
                CHECK(vkWaitForFences(device,1,&fence,VK_TRUE,1000000000));
            } else {
                uint64_t value=throttle.next();
                VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
                timeline.signalSemaphoreValueCount=1;timeline.pSignalSemaphoreValues=&value;
                sub.pNext=&timeline;sub.signalSemaphoreCount=1;sub.pSignalSemaphores=&semaphore;
                CHECK(vkQueueSubmit(queue,1,&sub,VK_NULL_HANDLE));
                CHECK(throttle.submitted_group(i+group==4,1000000000));
            }
        }
    };
    batch();
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    long long first=tick();
    unsigned batches=0;
    while(tick()-first<5*hz.QuadPart){batch();++batches;}
    long long end=tick();
    // Verify the generated UAV outside the timing window. Only a checksum
    // leaves the process. Wait for the host to own each readback.
    FUNC(vkCreateBuffer); FUNC(vkDestroyBuffer); FUNC(vkGetBufferMemoryRequirements);
    FUNC(vkBindBufferMemory); FUNC(vkCmdCopyImageToBuffer); FUNC(vkMapMemory); FUNC(vkUnmapMemory);
    constexpr size_t bytes=2048*2048*4;
    VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bc.size=bytes;bc.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer output;
    CHECK(vkCreateBuffer(device,&bc,nullptr,&output));
    vkGetBufferMemoryRequirements(device,output,&req);
    auto read=allocate(req,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    life.release.push_back([=]{vkDestroyBuffer(device,output,nullptr);});
    CHECK(vkBindBufferMemory(device,output,read,0));
    auto verify=buffers[4];
    CHECK(vkBeginCommandBuffer(verify,&begin));
    barrier.oldLayout=VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(verify,cs,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    VkBufferImageCopy copy{};
    copy.imageExtent=imageInfo.extent;
    copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    vkCmdCopyImageToBuffer(verify,image,barrier.newLayout,output,1,&copy);
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;host.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(verify,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,
                         1,&host,0,nullptr,0,nullptr);
    CHECK(vkEndCommandBuffer(verify));
    VkSubmitInfo last{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    last.commandBufferCount=1;last.pCommandBuffers=&verify;
    CHECK(vkResetFences(device,1,&fence));
    life.release.push_back([=]{vkDeviceWaitIdle(device);});
    CHECK(vkQueueSubmit(queue,1,&last,fence));
    CHECK(vkWaitForFences(device,1,&fence,VK_TRUE,1000000000));
    void* mapped=nullptr;
    CHECK(vkMapMemory(device,read,0,bytes,0,&mapped));
    auto pixels=static_cast<const unsigned char*>(mapped);
    unsigned checksum=2166136261u;
    unsigned varied=0;
    for(size_t i=0;i<bytes;++i){
        checksum=(checksum^pixels[i])*16777619u;
        varied+=pixels[i]!=pixels[0];
    }
    vkUnmapMemory(device,read);
    if (varied<bytes/2) throw std::runtime_error("empty shader output");
    std::printf("%lld %lld %lld %u %u %u %u %u %u\n",first,end,hz.QuadPart,batches,
                sel_dev.icd_json["device_id"].get<unsigned>(),
                sel_dev.icd_json["driver_version"].get<unsigned>(),
                family,unsigned(fam_sel.selected_flags),checksum);
    return 0;
} catch(const std::exception& ex) {
    std::fprintf(stderr,"%s\n",ex.what());
    return 1;
}
