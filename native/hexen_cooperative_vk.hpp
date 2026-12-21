// MIT. Include after Vulkan 1.2 headers. The producer owns the semaphore,
// command buffers and queue. Use a dedicated, initially zero timeline per queue.
// Do not use the throttle as the lifetime fence for resources or presentation.
#pragma once
namespace hexen::coop {
class Timeline {
    VkDevice device;
    VkSemaphore semaphore;
    PFN_vkWaitSemaphores wait;
    uint64_t submitted=0;
    unsigned depth;
public:
    Timeline(VkDevice dev,VkSemaphore sem,PFN_vkWaitSemaphores fn,unsigned ahead)
        :device(dev),semaphore(sem),wait(fn),depth(ahead) {}
    Timeline(const Timeline&)=delete;
    Timeline& operator=(const Timeline&)=delete;
    uint64_t next() const { return submitted+1; }
    // Call once after each successful signal submission. For the last batch
    // of a frame use drain=true before reusing its command buffers.
    VkResult submitted_group(bool drain,uint64_t timeout_ns) {
        ++submitted;
        if (!wait || !semaphore || !depth || depth>8 || !timeout_ns || timeout_ns>1000000000)
            return VK_ERROR_INITIALIZATION_FAILED;
        if (!drain && submitted<depth) return VK_SUCCESS;
        uint64_t value=drain?submitted:submitted-depth+1;
        VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        info.semaphoreCount=1;
        info.pSemaphores=&semaphore;
        info.pValues=&value;
        return wait(device,&info,timeout_ns);
    }
};
}
