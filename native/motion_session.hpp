#pragma once
// Loaded only on explicit request. Separate context and ION buffers. At most
// one HTP call outstanding. The display never consumes a late field.
class MotionSession final : public hexen::motion::Batch {
    using Clock=std::chrono::steady_clock;
    HexagonSession hex;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool stop=false, running=false, failed=false, skipped=false;
    int grid=0;
    uint64_t requests=0, delivered=0, busy=0, expired=0, oversized=0;
    const std::atomic<bool>* primary;
    uint64_t executed=0, deferred=0;
    bool occupied() {
        if(primary && primary->load()) { ++deferred; return true; }
        return false;
    }
    double device_ms=0, packing_ms=0, wait_ms=0;
    Clock::time_point packing_start,deadline;
    static double elapsed(Clock::time_point start) {
        return std::chrono::duration<double,std::milli>(Clock::now()-start).count();
    }
    void run() {
        std::unique_lock<std::mutex> lock(mutex);
        for(;;) {
            cv.wait(lock,[&]{return running || stop;});
            if(stop && !running) break;
            const int selected=grid;
            // The producer could have submitted between feature packing
            // and this worker waking. Discard instead of queuing behind it.
            if(Clock::now()>=deadline) {
                running=false;
                cv.notify_one();
                continue;
            }
            if(occupied()) {
                running=false;
                skipped=true;
                cv.notify_one();
                continue;
            }
            auto& slot=hex.unified_graphs[selected];
            lock.unlock();
            const auto start=Clock::now();
            try {
                hex.execute_unified_graph(selected,slot.ion_in_u16,uint32_t(slot.in_bytes),
                                          slot.ion_out_u16,uint32_t(slot.out_bytes));
                double duration=elapsed(start);
                lock.lock();
                device_ms+=duration;
                ++executed;
            } catch(const std::exception&) {
                lock.lock();
                failed=true;
            }
            running=false;
            cv.notify_one();
        }
    }
public:
    explicit MotionSession(const fs::path& dir,bool standalone=false,
                           const std::atomic<bool>* active=nullptr)
        :hex(dir,standalone?1000:-1,-1,true),primary(active) {
        if(hex.detected_htp_arch!=81 || hex.unified_graphs.size()!=2)
            throw std::runtime_error("Motion requires the V81 motion bundle");
        for(auto& slot:hex.unified_graphs) {
            if(!slot.ion_in_u16 || !slot.ion_out_u16)
                throw std::runtime_error("HTP motion requires ION");
            std::memset(slot.ion_in_u16,0,slot.in_bytes);
        }
        thread=std::thread([this]{run();});
    }
    ~MotionSession() override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stop=true;
        }
        cv.notify_one();
        thread.join();
    }
    uint16_t* begin(int n) override {
        std::lock_guard<std::mutex> lock(mutex);
        ++requests;
        if(n<=0 || n>9216) { ++oversized; return nullptr; }
        if(running || failed) { ++busy; return nullptr; }
        if(occupied()) return nullptr;
        packing_start=Clock::now();
        grid=n>512;
        auto& slot=hex.unified_graphs[grid];
        std::memset(slot.ion_in_u16,0,slot.in_bytes);
        return slot.ion_in_u16;
    }
    bool select_small(const int* rows,int n) override {
        // Called only by the sole packer between begin and infer, while the
        // worker is idle. ION slots are independent. Padding is never read
        // by other rows (the model has only 1x1 convolutions and ReLUs).
        if(grid!=1 || n<=0 || n>512) return false;
        auto* src=hex.unified_graphs[1].ion_in_u16;
        auto* dst=hex.unified_graphs[0].ion_in_u16;
        for(int i=0;i<n;++i) std::memcpy(dst+32*i,src+32*rows[i],32*sizeof(uint16_t));
        grid=0;
        ++small_batches;
        return true;
    }
    const uint16_t* infer() override {
        std::unique_lock<std::mutex> lock(mutex);
        packing_ms+=elapsed(packing_start);
        if(occupied()) return nullptr;
        const auto start=Clock::now();
        deadline=start+std::chrono::microseconds(900);
        skipped=false;
        running=true;
        cv.notify_one();
        cv.wait_until(lock,deadline,[&]{return !running;});
        wait_ms+=elapsed(start);
        if(skipped) return nullptr;
        if(running || failed || Clock::now()>=deadline) { ++expired; return nullptr; }
        ++delivered;
        return hex.unified_graphs[grid].ion_out_u16;
    }
    Json report() {
        std::lock_guard<std::mutex> lock(mutex);
        return Json{{"backend","QnnHtp"},{"arch",hex.detected_htp_arch},{"ion",true},
                    {"requests",requests},{"executed",executed},{"delivered",delivered},{"expired",expired},
                    {"deferred",deferred},{"busy",busy},{"oversized",oversized},{"accepted_tiles",accepted},{"failed",failed},
                    {"small_batches",small_batches},{"pan_tiles",pan_tiles},{"filtered_tiles",filtered_tiles},{"pan_frames",pan_frames},{"empty",empty},{"packed",packed},
                    {"pan_search_ms",pan_search_ms},{"pan_feature_ms",pan_feature_ms},
                    {"search_worker_ms",search_worker_ms},{"feature_worker_ms",feature_worker_ms},
                    {"validate_ms",validate_ms},
                    {"qnn_ms",device_ms},{"pack_ms",packing_ms},{"wait_ms",wait_ms}};
    }
};
