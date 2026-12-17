// Real worker thread with an immutable synthetic input ring instead of desktop capture.
#define wmain overlay_test_entry
#include "universal_hexagon_overlay.cpp"
#undef wmain

int wmain(int argc,wchar_t** argv) {
    if(argc!=6) return 2;
    const bool smooth=std::wstring(argv[5])==L"smooth";
    constexpr int w=2880,h=1800;
    const bool sequence=std::wstring(argv[3])==L"sequence";
    const int seconds=std::clamp(_wtoi(argv[4]),4,90);
    std::array<std::vector<uint32_t>,12> ring;
    for(unsigned i=0;i<ring.size();++i) {
        ring[i].resize(w*h);
        for(int y=0;y<h;++y) for(int x=0;x<w;++x) {
            const int u=x+int(i)*6;
            // The stress card has abrupt, high contrast edges and a wrap.
            // The second card uses a smooth pan back and forth with no cut.
            const unsigned v=smooth ? 24+std::abs(90-(u+y/3)%180)+std::abs(60-(y+u/4)%120)
                                    : ((u/24)*31+(y/29)*19+(u+y)%125)%198+25;
            ring[i][y*w+x]=0xff000000u | v | ((v+12)<<8) | ((v+27)<<16);
        }
    }
    OverlayState st;
    st.overlay_hwnd=CreateWindowExW(0,L"STATIC",L"HexEn test",0,0,0,1,1,
                                     HWND_MESSAGE,nullptr,GetModuleHandleW(nullptr),nullptr);
    if(!st.overlay_hwnd) return 3;
    st.rect={0,0,w,h,0,0,true};
    st.use_prefs=false;
    st.auto_preset=false;
    st.monitor_mode=true;
    st.should_capture=true;
    st.native_mode=true;
    st.enabled=true;
    st.sync_mode=false;
    st.local_motion=true;
    st.settle_repeats=std::wstring(argv[3])==L"old";
    st.share_cpu=sequence || std::wstring(argv[3])==L"shared";
    st.test_synth_capture_active=true;
    st.test_synth_w=w;
    st.test_synth_h=h;
    st.test_synth_bgra=reinterpret_cast<const uint8_t*>(ring.front().data());
    st.session_log_path=argv[2];
    struct Event { double time; const uint8_t* image; bool accepted; };
    std::vector<Event> events;
    events.reserve(16000);
    st.test_synth_present=[&](const uint8_t* p,bool accepted) {
        events.push_back({now_ms(),p,accepted});
    };
    int selected=0;
    load_presets_metadata(argv[1],"1x_384",st.presets,selected,st.panel_header_title,st.model_title);
    st.active_preset_idx=selected;
    st.num_presets=int(st.presets.size());
    std::thread worker([&]{run_worker(st,argv[1],8,true);});
    const auto limit=now_ms()+15000;
    while(!st.stop && !st.presented_frames && now_ms()<limit) Sleep(5);
    bool ok=st.presented_frames>0;
    auto begin=now_ms();
    int last=-1;
    bool preview=false;
    uint64_t previous=st.presented_frames;
    while(ok && !st.stop && now_ms()-begin<1000.*seconds) {
        const double t=now_ms()-begin;
        const int phase=sequence ? std::min(7,int(8*t/(1000.*seconds))) : 0;
        if(phase!=last) {
            if(last>=0) {
                std::printf("phase %d, frames %llu, calls %llu\n",last,
                    (unsigned long long)(st.presented_frames-previous),(unsigned long long)st.npu_calls);
                if(last!=5 && last!=6 && st.presented_frames==previous) ok=false;
                previous=st.presented_frames;
            }
            if(phase==1) neural::change(st.neural_family.load(),4,25);
            if(phase==2) st.active_preset_idx=selected+1;
            if(phase==3) st.sync_mode=true;
            if(phase==4) { st.active_preset_idx=selected; st.share_cpu=false; }
            if(phase==5) { st.enabled=false; st.lens_feed.request({60,60,520,330}); }
            if(phase==6) { preview=st.lens_feed.available.load(); st.lens_feed.request({0,0,1300,800}); }
            if(phase==7) {
                preview=preview && st.lens_feed.available.load();
                st.lens_feed.request({});
                st.sync_mode=false; st.share_cpu=true;
                neural::change(st.neural_family.load(),0,25);
                st.enabled=true;
            }
            last=phase;
            st.notify_worker();
        }
        {
            std::lock_guard<std::mutex> lock(st.test_synth_mu);
            const auto tick=int(t/20);
            const size_t image=smooth ? std::abs(11-tick%22) : tick%ring.size();
            st.test_synth_bgra=reinterpret_cast<const uint8_t*>(ring[image].data());
        }
        Sleep(1);
    }
    ok=ok && !st.stop && st.presented_frames>previous && (!sequence || (preview && last==7));
    st.stop=true;
    st.notify_worker();
    worker.join();
    DestroyWindow(st.overlay_hwnd);
    if(!sequence && ok) {
        std::vector<double> times;
        const uint8_t* previous_image=nullptr;
        double last_time=0;
        unsigned corrected=0,seen=0;
        bool valid=false;
        for(const auto& event:events) {
            if(event.time<begin+500 || event.time>=begin+seconds*1000) continue;
            if(event.image!=previous_image) {
                if(previous_image) {
                    times.push_back(event.time-last_time);
                    corrected+=valid;
                }
                ++seen;
                valid=false;
                previous_image=event.image;
                last_time=event.time;
            }
            valid|=event.accepted;
        }
        corrected+=valid;
        ok=seen>20;
        Json report=read_json(argv[2]);
        report["input_changes"]={{"count",seen},{"with_edit",corrected},
             {"hz",seen/(seconds-.5)},{"p95_ms",percentile(times,.95)},{"p99_ms",percentile(times,.99)}};
        std::ofstream file{fs::path(argv[2])};
        file<<report.dump(2);
    }
    if(!st.worker_error.empty()) std::fprintf(stderr,"%s\n",st.worker_error.c_str());
    std::printf("frames %llu, lens %d\n",(unsigned long long)st.presented_frames,preview);
    return ok && st.worker_error.empty()?0:4;
}
