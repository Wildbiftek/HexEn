// Included inside the Vulkan replay lab. One reusable compute command buffer,
// one acquire semaphore retired by its submission fence, and a separate binary
// presentation semaphore per image. Present IDs control the display backlog.
template<class Record, class Prepare>
Json present_trial(PFN_vkGetInstanceProcAddr get,VkInstance instance,VkPhysicalDevice pd,VkDevice dev,
                   VkQueue queue,uint32_t family,VkCommandBuffer cmd,VkFence fence,Record record,Prepare prepare,
                   uint32_t w,uint32_t h,int depth,bool direct,double seconds,bool overlap) {
    Undo lifetime;
    auto check=[](VkResult result,const char* step) {
        if (result!=VK_SUCCESS) throw std::runtime_error(std::string(step)+" VkResult "+std::to_string(result));
    };
#define INSTANCE(fn) auto fn=reinterpret_cast<PFN_##fn>(get(instance,#fn)); if (!fn) throw std::runtime_error(#fn)
    INSTANCE(vkGetDeviceProcAddr);
    INSTANCE(vkCreateWin32SurfaceKHR); INSTANCE(vkDestroySurfaceKHR);
    INSTANCE(vkGetPhysicalDeviceSurfaceSupportKHR); INSTANCE(vkGetPhysicalDeviceSurfaceFormatsKHR);
    INSTANCE(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
#undef INSTANCE
#define DEVICE(fn) auto fn=reinterpret_cast<PFN_##fn>(vkGetDeviceProcAddr(dev,#fn)); if (!fn) throw std::runtime_error(#fn)
    DEVICE(vkCreateSwapchainKHR); DEVICE(vkDestroySwapchainKHR); DEVICE(vkGetSwapchainImagesKHR);
    DEVICE(vkCreateImageView); DEVICE(vkDestroyImageView);
    DEVICE(vkCreateSemaphore); DEVICE(vkDestroySemaphore);
    DEVICE(vkAcquireNextImageKHR); DEVICE(vkQueuePresentKHR); DEVICE(vkWaitForPresentKHR);
    DEVICE(vkResetCommandBuffer); DEVICE(vkBeginCommandBuffer); DEVICE(vkEndCommandBuffer);
    DEVICE(vkWaitForFences); DEVICE(vkResetFences); DEVICE(vkQueueSubmit); DEVICE(vkDeviceWaitIdle);
#undef DEVICE
    HWND wnd=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_NOREDIRECTIONBITMAP,
        L"STATIC",L"HexEn generated scRGB replay",WS_POPUP,0,0,w,h,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
    if (!wnd) throw std::runtime_error("WSI window");
    lifetime.fns.push_back([=]{ DestroyWindow(wnd); });
    VkWin32SurfaceCreateInfoKHR win{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    win.hwnd=wnd; win.hinstance=GetModuleHandleW(nullptr);
    VkSurfaceKHR surface{};
    check(vkCreateWin32SurfaceKHR(instance,&win,nullptr,&surface),"surface");
    lifetime.fns.push_back([=]{ vkDestroySurfaceKHR(instance,surface,nullptr); });
    VkBool32 supported{};
    check(vkGetPhysicalDeviceSurfaceSupportKHR(pd,family,surface,&supported),"support");
    VkSurfaceCapabilitiesKHR caps{};
    check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd,surface,&caps),"caps");
    uint32_t count=0;
    check(vkGetPhysicalDeviceSurfaceFormatsKHR(pd,surface,&count,nullptr),"format count");
    std::vector<VkSurfaceFormatKHR> formats(count);
    check(vkGetPhysicalDeviceSurfaceFormatsKHR(pd,surface,&count,formats.data()),"formats");
    const auto format=VK_FORMAT_R16G16B16A16_SFLOAT;
    const auto color=VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
    const auto usage=direct?VK_IMAGE_USAGE_STORAGE_BIT:VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!supported || (caps.currentExtent.width!=UINT32_MAX &&
        (caps.currentExtent.width!=w || caps.currentExtent.height!=h)) ||
        !(caps.supportedCompositeAlpha&VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ||
        !(caps.supportedUsageFlags&usage) ||
        !std::any_of(formats.begin(),formats.end(),[&](auto f){return f.format==format && f.colorSpace==color;}))
        throw std::runtime_error("Unsupported scRGB presentation path, usage mask "+std::to_string(caps.supportedUsageFlags));
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface=surface;
    ci.minImageCount=std::max(3u,caps.minImageCount);
    if (caps.maxImageCount) ci.minImageCount=std::min(ci.minImageCount,caps.maxImageCount);
    ci.imageFormat=format; ci.imageColorSpace=color; ci.imageExtent={w,h}; ci.imageArrayLayers=1;
    ci.imageUsage=usage; ci.imageSharingMode=VK_SHARING_MODE_EXCLUSIVE; ci.preTransform=caps.currentTransform;
    ci.compositeAlpha=VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR; ci.presentMode=VK_PRESENT_MODE_FIFO_KHR;
    ci.clipped=VK_TRUE;
    VkSwapchainKHR chain{};
    check(vkCreateSwapchainKHR(dev,&ci,nullptr,&chain),"swapchain");
    lifetime.fns.push_back([=]{ vkDestroySwapchainKHR(dev,chain,nullptr); });
    check(vkGetSwapchainImagesKHR(dev,chain,&count,nullptr),"image count");
    std::vector<VkImage> images(count);
    check(vkGetSwapchainImagesKHR(dev,chain,&count,images.data()),"images");
    std::vector<VkImageView> views(count);
    std::vector<VkSemaphore> done(count);
    auto make_semaphore=[&] {
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore sem{};
        check(vkCreateSemaphore(dev,&si,nullptr,&sem),"semaphore");
        lifetime.fns.push_back([=]{ vkDestroySemaphore(dev,sem,nullptr); });
        return sem;
    };
    auto acquired=make_semaphore();
    for (uint32_t i=0;i<count;++i) {
        done[i]=make_semaphore();
        if (!direct) continue;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image=images[i]; vi.viewType=VK_IMAGE_VIEW_TYPE_2D; vi.format=format;
        vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        check(vkCreateImageView(dev,&vi,nullptr,&views[i]),"storage view");
        lifetime.fns.push_back([=,view=views[i]]{ vkDestroyImageView(dev,view,nullptr); });
    }
    lifetime.fns.push_back([=]{ vkDeviceWaitIdle(dev); });
    ShowWindow(wnd,SW_SHOWNOACTIVATE);
    const auto hz=qpc_hz();
    auto ms=[&](int64_t ticks){return double(ticks)*1000/hz;};
    const uint64_t timeout=500000000;
    uint64_t submitted=0,retired=0;
    std::vector<int64_t> starts,observations,calls,returns,finished;
    std::vector<double> sources,ages;
    std::vector<double> intervals,latencies,fences,acquires;
    int64_t last=0;
    auto wait_id=[=](uint64_t id) {
        check(vkWaitForPresentKHR(dev,chain,id,timeout),"wait present");
        return qpc_now();
    };
    auto retire=[&](int64_t t) {
        ++retired;
        if (sources.at(retired-1)>0) observations.push_back(t);
        if (retired>16) {
            intervals.push_back(ms(t-last));
            latencies.push_back(ms(t-starts.at(retired-1)));
            double source=sources.at(retired-1);
            if (source>0) ages.push_back(ms(t)-source);
        }
        last=t;
    };
    const auto begin=qpc_now();
    while (ms(qpc_now()-begin)<seconds*1000) {
        MSG message{};
        while (PeekMessageW(&message,nullptr,0,0,PM_REMOVE)) {
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        if (!IsWindowVisible(wnd)) throw std::runtime_error("Interrupted trial");
        // GPU fence already retired. Overlap only the previous ID wait, never
        // reuse an in-flight staging buffer or hold an image across inference.
        if (overlap && submitted>retired) {
            int64_t completed{};
            VulkanTrialWork pending([&]{ completed=wait_id(retired+1); });
            sources.push_back(prepare());
            pending.join();
            retire(completed);
        } else {
            if (submitted-retired>=uint64_t(depth)) retire(wait_id(retired+1));
            sources.push_back(prepare());
        }
        uint32_t image{};
        auto a=qpc_now();
        check(vkAcquireNextImageKHR(dev,chain,timeout,acquired,VK_NULL_HANDLE,&image),"acquire");
        if (submitted>=16) acquires.push_back(ms(qpc_now()-a));
        check(vkResetCommandBuffer(cmd,0),"reset");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(cmd,&bi),"begin");
        record(images[image],views[image],.45f+.15f*std::sin(float(submitted)*.025f));
        check(vkEndCommandBuffer(cmd),"end");
        check(vkResetFences(dev,1,&fence),"reset fence");
        VkPipelineStageFlags stage=direct?VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT:VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO,nullptr,1,&acquired,&stage,1,&cmd,1,&done[image]};
        starts.push_back(qpc_now());
        check(vkQueueSubmit(queue,1,&si,fence),"submit");
        ++submitted;
        VkPresentIdKHR id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR,nullptr,1,&submitted};
        VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,&id,1,&done[image],1,&chain,&image,nullptr};
        calls.push_back(qpc_now());
        check(vkQueuePresentKHR(queue,&present),"present");
        returns.push_back(qpc_now());
        check(vkWaitForFences(dev,1,&fence,VK_TRUE,timeout),"fence");
        finished.push_back(qpc_now());
        if (submitted>16) fences.push_back(ms(finished.back()-starts.back()));
    }
    while (retired<submitted) retire(wait_id(retired+1));
    if (intervals.size()<12) throw std::runtime_error("Too few present events");
    return {{"api","vulkan"},{"start_qpc",begin},{"end_qpc",last},{"hz",hz},{"direct",direct},{"depth",depth},{"images",count},{"usage",caps.supportedUsageFlags},
            {"present_qpc",calls},{"return_qpc",returns},{"submit_qpc",starts},{"fence_qpc",finished},{"drain_ms",sources},
            {"observed_qpc",observations},{"overlap",overlap},{"arrival_to_observed_ms",stats_ms(ages)},{"presented_ids",retired},{"rate_hz",retired*1000/ms(last-begin)},{"acquire_ms",stats_ms(acquires)},
            {"submit_to_fence_observed_ms",stats_ms(fences)},{"submit_to_present_observed_ms",stats_ms(latencies)},
            {"observed_interval_ms",stats_ms(intervals)}};
}
