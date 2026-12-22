#pragma once
#include <windows.h>
#include <exception>
#include <functional>
#include <stdexcept>
#include <utility>

// One outstanding callback. Join before releasing a mapped texture or WSI
// object, including on exceptions. Use the OS pool instead of creating a
// thread for each capture or presentation.
class VulkanTrialWork {
    std::function<void()> fn;
    std::exception_ptr error;
    PTP_WORK work;
    static void CALLBACK invoke(PTP_CALLBACK_INSTANCE, void* ctx, PTP_WORK) noexcept {
        auto& job=*static_cast<VulkanTrialWork*>(ctx);
        try { job.fn(); }
        catch (...) { job.error=std::current_exception(); }
    }
public:
    explicit VulkanTrialWork(std::function<void()> task)
        : fn(std::move(task)),work(CreateThreadpoolWork(invoke,this,nullptr)) {
        if (!work) throw std::runtime_error("Cannot schedule trial work");
        SubmitThreadpoolWork(work);
    }
    VulkanTrialWork(const VulkanTrialWork&)=delete;
    ~VulkanTrialWork() {
        WaitForThreadpoolWorkCallbacks(work,FALSE);
        CloseThreadpoolWork(work);
    }
    void join() {
        WaitForThreadpoolWorkCallbacks(work,FALSE);
        if (error) std::rethrow_exception(error);
    }
};
