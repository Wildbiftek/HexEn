// Render the real panel into a memory bitmap using synthetic telemetry.
// No screen capture, application settings, models or graphics driver required.
#define HEXEN_PANEL_TESTS
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <cassert>
#include <chrono>
#include "overlay_extras.hpp"

namespace unified_panel {
struct PanelProbe {
    static void grab(OverlayControlPanel& p) {
        POINT before{},after{},hidden{};
        assert(GetCursorPos(&before));
        HWND focus=GetForegroundWindow();
        p.show(true);
        assert(p.grab_bound_);
        UpdateWindow(p.hwnd_);
        POINT target=p.grab_point();
        assert(ClientToScreen(p.hwnd_,&target));
        SendMessageW(p.hwnd_,WM_HOTKEY,p.kGrab,0);
        GetCursorPos(&after);
        p.show(false);
        SetCursorPos(before.x,before.y);
        SendMessageW(p.hwnd_,WM_HOTKEY,p.kGrab,0);
        GetCursorPos(&hidden);
        assert(!p.grab_bound_ && hidden.x==before.x && hidden.y==before.y);
        std::fprintf(stderr,"grab %ld,%ld => %ld,%ld expected %ld,%ld focus %d\n",before.x,before.y,after.x,after.y,target.x,target.y,focus==GetForegroundWindow());
        assert(after.x==target.x && after.y==target.y && focus==GetForegroundWindow());
        std::puts("Panel cursor, focus and hidden checks passed");
    }
    static constexpr int base_w=666,base_h=338;
    static void geometry() {
        LensFeed gate;
        int rescans=0;
        gate.changed=[&]{++rescans;};
        gate.request({0,0,base_w,base_h});
        assert(gate.overlaps(0,0,2880,1800));
        for(int x=1;x<=100;++x) gate.request({x,0,x+base_w,base_h});
        assert(rescans==1);
        gate.request({2879,0,2879+base_w,base_h});
        assert(rescans==2);
        gate.request({0,0,base_w,base_h});
        assert(rescans==3);
        gate.clear();
        assert(rescans==4);
        for(int panel:{284,396}) for(float scale:{1.0f,1.5f,2.5f}) {
            const auto size=LensShape::fit(panel,scale,2880,1158);
            const int r=LensShape::radiusFor(size.cx);
            const auto base=LensShape::face(size.cx/2,LensShape::Hex::height(r),r);
            assert(std::abs((base.right-base.left+1)-int(std::lround(panel*scale)))<=2);
            assert(LensShape::anchor(size.cx)==size.cx/2);
            LensArt art;
            std::vector<uint32_t> pane(size.cx*size.cy);
            art.draw(pane.data(),size.cx,size.cy,nullptr);
            assert(!art.bands.empty());
            // Changes elsewhere on the desktop must not dirty the glass.
            LensFeed::Sample original,changed;
            original.pitch=size.cx;
            original.area={0,0,size.cx,size.cy};
            auto pixels=std::make_shared<std::vector<uint8_t>>(size.cx*size.cy*4,90);
            original.pixels=pixels;
            changed=original;
            auto edited=std::make_shared<std::vector<uint8_t>>(*pixels);
            changed.pixels=edited;
            edited->front()=123;
            assert(art.unchanged(original,changed));
            (*edited)[(size.cy/2*size.cx+size.cx/2)*4+2]^=1;
            assert(!art.unchanged(original,changed));
            changed.area.left=1;
            assert(!art.unchanged(original,changed));
            int cool=0,warm=0,partial=0;
            for(auto band:art.bands) {
                const auto inside=LensShape::face(size.cx/2,band.y-size.cy/2,r);
                assert(inside.contains(band.begin) && inside.contains(band.end-1));
                for(int x=band.begin;x<band.end;++x) {
                    const auto color=pane[band.y*size.cx+x];
                    const unsigned alpha=color>>24;
                    assert(alpha>0);
                    for(int shift:{0,8,16}) assert(((color>>shift)&255)<=alpha);
                    if(alpha<255) {
                        ++partial;
                        if((color&255)>((color>>16)&255)) ++cool;
                        if((color&255)<((color>>16)&255)) ++warm;
                        assert(LensArt::over(color,0xffffffff)!=LensArt::over(color,0xff000000));
                    }
                    assert((LensArt::over(color,0xff373737)>>24)==255);
                    assert(LensArt::over(color,0)==color);
                }
            }
            assert(warm>panel*scale && cool>panel*scale && partial>panel*scale*8);
            // Compare every tinted span and scalar tail, including a clip
            // through the glass, to independent per-pixel composition.
            std::vector<uint32_t> active=pane;
            for(size_t i=0;i<pixels->size();++i) (*pixels)[i]=uint8_t(i*17+(i>>8));
            for(int cut:{0,17,int(size.cx/3)}) {
                original.area={cut,cut/3,size.cx-cut,size.cy-cut/3};
                original.origin=size_t(original.area.top)*size.cx+cut;
                art.draw(active.data(),size.cx,size.cy,&original,false);
                for(int y=0;y<size.cy;++y) {
                    const auto row=LensShape::face(size.cx/2,y-size.cy/2,r);
                    for(int x=0;x<size.cx;++x) {
                        const int at=y*size.cx+x;
                        const uint32_t src=row.contains(x)?original.at(x,y):0;
                        assert(active[at]==LensArt::over(pane[at],src));
                    }
                }
            }
            assert(pane[(size.cy/2)*size.cx+size.cx/2]==0);
            assert(size.cy<=1158 && size.cx<=2880);
            auto limited=LensShape::fit(panel,scale,1280,390);
            assert(limited.cx<=1280 && limited.cy<=390);
            assert(!LensShape::fit(panel,scale,500,40).cy);
        }
    }
    static int folds(const OverlayControlPanel& p) { return p.folded_; }
    static bool position_matches(OverlayControlPanel& p,PanelStrip& l) {
        RECT owner{},glass{};
        GetWindowRect(p.hwnd(),&owner);
        GetWindowRect(l.window,&glass);
        const int width=glass.right-glass.left;
        return glass.bottom==owner.top &&
               glass.left+width/2==owner.left+p.panel_width()/2;
    }
    // Time host-side drag rasterization independently of model and DWM time.
    // Baseline materializes each viewport and repaints the complete backing.
    static void benchmark() {
        using Clock=std::chrono::steady_clock;
        constexpr int w=2880,h=1800;
        std::vector<uint8_t> pixels(size_t(w)*h*4);
        for(size_t i=0;i<pixels.size();++i) pixels[i]=uint8_t(i*17+(i>>13));
        for(float scale:{1.0f,2.5f}) {
            auto size=LensShape::fit(396,scale,w,1142);
            const int sw=size.cx,sh=size.cy;
            LensFeed feed;
            LensFeed::Sample sample;
            feed.request({0,0,sw,sh});
            auto input=pixels;
            feed.publish(input,w,h,0,0,2,1.75f);
            auto copy=std::make_shared<std::vector<uint8_t>>(size_t(sw)*sh*4);
            LensArt art;
            const auto cold=Clock::now();
            art.prepare(sw,sh);
            const auto build=std::chrono::duration<double,std::milli>(Clock::now()-cold).count();
            std::printf("%.1fx prepare %.4f ms\n",scale,build);
            std::vector<uint32_t> output(sw*sh),reference(sw*sh);
            art.draw(output.data(),sw,sh,nullptr);
            std::array<std::vector<double>,2> times;
            for(int i=0;i<68;++i) {
                for(int j=0;j<2;++j) {
                    const bool reuse=(i+j)%2;
                    const int x=(i*37)%(w-sw),y=(i*29)%(h-sh);
                    const auto start=Clock::now();
                    feed.request({x,y,x+sw,y+sh});
                    assert(feed.read(sample));
                    if(reuse) art.draw(output.data(),sw,sh,&sample,false);
                    else {
                        auto crop=sample;
                        for(int row=0;row<sh;++row)
                            std::memcpy(copy->data()+size_t(row)*sw*4,sample.row(0,row),sw*4);
                        crop.origin=0; crop.pitch=sw; crop.pixels=copy;
                        art.draw(reference.data(),sw,sh,&crop);
                    }
                    const double ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
                    if(i>=4) times[reuse].push_back(ms);
                }
                assert(output==reference);
            }
            for(int mode=0;mode<2;++mode) {
                auto& rows=times[mode];
                std::sort(rows.begin(),rows.end());
                std::printf("%.1fx %s n=%zu median %.4f ms p95 %.4f ms\n",scale,
                            mode?"shared":"copy",rows.size(),(rows[31]+rows[32])/2,rows[60]);
            }
            auto peer=sample;
            auto duplicate=std::make_shared<std::vector<uint8_t>>(*sample.pixels);
            peer.pixels=duplicate;
            const auto start=Clock::now();
            int skipped=0;
            for(int i=0;i<64;++i) {
                (*duplicate)[i]^=1;
                skipped+=art.unchanged(sample,peer);
            }
            const auto total=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
            assert(skipped==64);
            std::printf("%.1fx unchanged checks %d/64 mean %.4f ms\n",scale,skipped,total/64);
            art.draw(output.data(),sw,sh,nullptr,false);
            art.draw(reference.data(),sw,sh,nullptr);
            assert(output==reference);
        }
    }
    static void parking(OverlayControlPanel& p) {
        RECT origin{};
        GetWindowRect(p.hwnd(),&origin);
        for(RECT area:{RECT{0,0,2880,1710},RECT{-1920,-1080,0,-48},RECT{52,0,1366,768}}) {
            for(float scale:{1.0f,1.5f,2.5f}) {
                p.lens_.scale=scale;
                RECT r{area.left-50,area.bottom+300,0,0};
                p.fit_in(r,area);
                assert(r.top+OverlayControlPanel::parked_h==area.bottom);
                assert(r.bottom>area.bottom && r.left>=area.left && r.right<=area.right);
                auto glass=LensShape::fit(p.panel_width(),scale,area.right-area.left,p.lens_room(area));
                assert(r.top-glass.cy>=area.top);
                p.fit_in(r,area,true);
                assert(r.bottom+p.reserved_tail()<=area.bottom);
            }
        }
        p.lens_.scale=PanelStrip::kDefaultScale;
        const RECT area=PanelStrip::panel_area(origin);
        RECT parked=origin;
        OffsetRect(&parked,0,area.bottom-2-origin.top);
        SendMessageW(p.hwnd(),WM_MOVING,0,reinterpret_cast<LPARAM>(&parked));
        SetWindowPos(p.hwnd(),nullptr,parked.left,parked.top,0,0,SWP_NOACTIVATE|SWP_NOSIZE|SWP_NOZORDER);
        SendMessageW(p.hwnd(),WM_EXITSIZEMOVE,0,0);
        assert(p.parked_ && !p.marquee_.shown());
        DWORD mode=0;
        assert(GetWindowDisplayAffinity(p.hwnd(),&mode) && mode==WDA_EXCLUDEFROMCAPTURE);
        if(p.visible_) {
            RECT glass{};
            assert(p.lens_.shown() && GetWindowRect(p.lens_.window,&glass));
            assert(glass.bottom==parked.top);
        }
        HRGN clip=CreateRectRgn(0,0,0,0);
        assert(GetWindowRgn(p.hwnd(),clip)==SIMPLEREGION);
        assert(PtInRegion(clip,10,OverlayControlPanel::parked_h-1));
        assert(!PtInRegion(clip,10,OverlayControlPanel::parked_h));
        DeleteObject(clip);
        const auto pt=MAKELPARAM(parked.left+p.panel_width()/2,parked.top+46);
        assert(SendMessageW(p.hwnd(),WM_NCHITTEST,0,pt)==HTCAPTION);
        RECT raise{};
        assert(p.find_button("Raise",raise));
        SendMessageW(p.hwnd(),WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(raise.left+5,raise.top+5));
        assert(!p.parked_ && !p.clip_h_ && !p.find_button("Raise",raise));
        RECT back{};
        GetWindowRect(p.hwnd(),&back);
        assert(back.bottom+p.reserved_tail()<=area.bottom);
        SetWindowPos(p.hwnd(),nullptr,origin.left,origin.top,0,0,SWP_NOACTIVATE|SWP_NOSIZE|SWP_NOZORDER);
    }
    // Exercise the actual layered window at compositor-paced positions.
    // Every probe uses screen coordinates encoded in a generated image.
    // No desktop pixels are sampled. DwmFlush is a pacing signal only.
    static void drag_clock() {
        HMODULE dwm=LoadLibraryExW(L"dwmapi.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        assert(dwm);
        auto flush=reinterpret_cast<HRESULT(WINAPI*)()>(GetProcAddress(dwm,"DwmFlush"));
        assert(flush);
        RECT work{};
        assert(SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0));
        const int w=work.right-work.left,h=work.bottom-work.top;
        HWND owner=CreateWindowExW(WS_EX_TOOLWINDOW,L"STATIC",L"HexEn generated crop",
            WS_POPUP,work.left,work.top,396,40,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
        assert(owner);
        std::vector<uint8_t> pixels(size_t(w)*h*4);
        auto color=[&](int x,int y){ return 0xff000000u | ((y*w+x)&0xffffff); };
        for(int y=0;y<h;y++) for(int x=0;x<w;x++) {
            auto c=color(x,y);
            std::memcpy(pixels.data()+4*(y*w+x),&c,4);
        }
        using Clock=std::chrono::steady_clock;
        for(float scale:{1.0f,2.5f}) {
            PanelStrip pane;
            LensFeed feed;
            pane.create(owner,true,&feed,nullptr);
            pane.scale=scale;
            pane.headroom=h;
            pane.show(true);
            pane.set_docked(false);
            auto input=pixels;
            feed.publish(input,w,h,work.left,work.top,2,1.75f);
            const int sw=pane.art.width,sh=pane.art.height;
            assert(sw>0 && sh>0 && w>=sw && h>=sh);
            std::vector<double> costs,intervals;
            auto last=Clock::now();
            for(int i=-24;i<360;i++) {
                MSG msg{};
                while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&msg);
                const LONG x=work.left+LONG((w-sw)*(.5+.45*std::sin(i*.023)));
                const LONG y=work.top+LONG((h-sh)*(.5+.4*std::cos(i*.031)));
                const auto start=Clock::now();
                pane.floating={x,y,x+sw,y+sh};
                pane.place();
                const auto finish=Clock::now();
                RECT rect{};
                assert(GetWindowRect(pane.window,&rect) && EqualRect(&rect,&pane.floating));
                for(int dx:{-sw/8,0,sw/8}) for(int dy:{-sh/8,0,sh/8}) {
                    int u=sw/2+dx,v=sh/2+dy,index=v*sw+u;
                    auto c=color(x+u-work.left,y+v-work.top);
                    assert(pane.has_frame && pane.frame.at(u,v)==c);
                    assert(pane.glass_pixels[index]==LensArt::over(pane.art.backing[index],c));
                }
                assert(SUCCEEDED(flush()));
                auto now=Clock::now();
                if(i>=0) {
                    costs.push_back(std::chrono::duration<double,std::milli>(finish-start).count());
                    intervals.push_back(std::chrono::duration<double,std::milli>(now-last).count());
                }
                last=now;
            }
            std::sort(costs.begin(),costs.end());
            std::sort(intervals.begin(),intervals.end());
            std::printf("%.1fx %dx%d n=360 place p50 %.3f p95 %.3f p99 %.3f max %.3f ms, flush interval p50 %.3f p95 %.3f max %.3f ms, over 12.5 ms %d\n",
                scale,sw,sh,costs[179],costs[341],costs[356],costs.back(),intervals[179],intervals[341],
                intervals.back(),int(intervals.end()-std::upper_bound(intervals.begin(),intervals.end(),12.5)));
            pane.destroy();
        }
        DestroyWindow(owner);
        FreeLibrary(dwm);
    }
    static void visible_strips(OverlayControlPanel& p,LensFeed& feed) {
        auto& l=p.lens_;
        auto& m=p.marquee_;
        auto check=[&](bool visible) {
            assert(feed.wanted==visible);
            for(auto surface:{p.hwnd(),m.window}) {
                BYTE opacity=0;
                DWORD flags=0;
                assert(GetLayeredWindowAttributes(surface,nullptr,&opacity,&flags));
                assert(flags==LWA_ALPHA && opacity==255);
            }
            for(auto* part:{&l,&m}) {
                assert(part->shown()==visible);
                assert(bool(IsWindowVisible(part->window))==visible);
                DWORD mode=0;
                assert(GetWindowDisplayAffinity(part->window,&mode) && mode==WDA_EXCLUDEFROMCAPTURE);
            }
        };
        p.show(true);
        check(true);
        parking(p);
        check(true);
        const auto def_sz=LensShape::fit(p.panel_width(),PanelStrip::kDefaultScale,2880,l.headroom);
        const int def_w=def_sz.cx, def_h=def_sz.cy;
        std::vector<uint8_t> sample(20*20*4,130);
        const auto t=GetTickCount64();
        RECT glass{};
        GetWindowRect(l.window,&glass);
        feed.publish(sample,20,20,glass.left+18,glass.top+10,2,1.75f);
        l.update(p.hooks_.get_telemetry(),false);
        l.tick(t);
        assert(l.has_frame && l.frame.at(18,10)==0xff828282 && l.frame.at(17,10)==0);
        assert(!l.frame.at(38,10));
        assert(!feed.overlaps(glass.left-1,glass.top,2,1));
        assert(feed.overlaps(glass.left+def_w/2,glass.top+def_h/2,1,1));
        assert(!feed.overlaps(glass.right,glass.top,20,20));
        RECT owner{};
        GetWindowRect(p.hwnd(),&owner);
        SetWindowPos(p.hwnd(),nullptr,owner.left+8,owner.top+4,0,0,SWP_NOACTIVATE|SWP_NOSIZE|SWP_NOZORDER);
        assert(l.has_frame && l.frame.at(10,6)==0xff828282 && !l.frame.at(30,6));
        RECT shifted{};
        GetWindowRect(l.window,&shifted);
        assert(shifted.left==glass.left+8 && shifted.top==glass.top+4);
        // One frame, multiple real WM_MOVE events. Verify the exact new
        // center immediately, with no timer or worker frame in between.
        constexpr int stride=1600, ramp_h=540;
        std::vector<uint8_t> ramp(size_t(stride)*ramp_h*4);
        for(int i=0;i<stride*ramp_h;++i) {
            ramp[4*i]=uint8_t(i);
            ramp[4*i+1]=uint8_t(i>>8);
            ramp[4*i+2]=uint8_t(i>>16);
        }
        feed.publish(ramp,stride,ramp_h,glass.left,glass.top,2,1.75f);
        for(int dx:{132,591,12,0}) {
            SetWindowPos(p.hwnd(),nullptr,owner.left+dx,owner.top,0,0,SWP_NOACTIVATE|SWP_NOSIZE|SWP_NOZORDER);
            RECT moved{};
            GetWindowRect(l.window,&moved);
            assert(moved.left==glass.left+dx && moved.top==glass.top);
            const int x=def_w/2,y=def_h/2;
            assert(l.has_frame && l.frame.at(x,y)==(0xff000000u|unsigned(y*stride+x+dx)));
        }
        UpdateWindow(l.window);
        assert(position_matches(p,l));
        // Deliver only the ready notification, without waiting for an idle
        // WM_PAINT. A single changing pixel must reach the layered DIB now.
        auto check_updates=[&] {
            RECT bounds{};
            GetWindowRect(l.window,&bounds);
            const int x=l.art.width/2+1, y=l.art.height/2+1;
            const int at=y*l.art.width+x;
            std::vector<uint8_t> pixels;
            for(int i=0;i<48;++i) {
                pixels.assign(9*9*4,0);
                pixels[4*(4*9+4)]=uint8_t(i*5);
                feed.publish(pixels,9,9,bounds.left+x-4,bounds.top+y-4,2,1.75f);
                MSG msg{};
                assert(PeekMessageW(&msg,l.window,LensFeed::ready,LensFeed::ready,PM_REMOVE));
                DispatchMessageW(&msg);
                assert(l.frame.at(x,y)==(0xff000000u|unsigned(i*5)));
                assert(l.glass_pixels[at]==LensArt::over(l.art.backing[at],l.frame.at(x,y)));
            }
        };
        check_updates();
        const auto surface=l.bitmap;
        // Drag the lens out of its dock, then move the panel independently.
        auto drag=[&](int dx,int dy) {
            SendMessageW(l.window,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(280,135));
            SendMessageW(l.window,WM_MOUSEMOVE,MK_LBUTTON,MAKELPARAM(280+dx,135+dy));
            SendMessageW(l.window,WM_LBUTTONUP,0,MAKELPARAM(280,135));
        };
        drag(140,80);
        RECT detached{},fixed{};
        GetWindowRect(l.window,&detached);
        assert(!l.docked && detached.left==glass.left+140 && detached.top==glass.top+80);
        SetWindowPos(p.hwnd(),nullptr,owner.left+60,owner.top,0,0,SWP_NOACTIVATE|SWP_NOSIZE|SWP_NOZORDER);
        GetWindowRect(l.window,&fixed);
        assert(EqualRect(&detached,&fixed));
        drag(-80,-80);
        assert(l.docked && position_matches(p,l) && l.bitmap==surface);
        SendMessageW(l.window,WM_LBUTTONDBLCLK,MK_LBUTTON,MAKELPARAM(280,135));
        assert(!l.docked);
        SendMessageW(l.window,WM_LBUTTONDBLCLK,MK_LBUTTON,MAKELPARAM(280,135));
        assert(l.docked);
        assert(l.art.artwork && l.art.width==def_w);
        UpdateWindow(m.window);
        for(int layout=0;layout<2;++layout) {
            auto cycle=[&]{p.toggle_strip(1,true);};
            cycle();
            assert(l.scale==PanelStrip::kZoomScale && l.shown() && feed.wanted && position_matches(p,l));
            auto sized=LensShape::fit(p.panel_width(),PanelStrip::kZoomScale,2880,l.headroom);
            assert(sized.cx==l.art.width && sized.cy==l.art.height);
            check_updates();
            const int r=LensShape::radiusFor(sized.cx);
            const auto base=LensShape::face(sized.cx/2,LensShape::Hex::height(r),r);
            std::printf("Dock %d px, 2.5x edge %d px, surface %ld x %ld\n",p.panel_width(),
                        base.right-base.left+1,sized.cx,sized.cy);
            cycle();
            assert(!l.shown() && !feed.wanted && !l.bitmap && m.shown());
            cycle();
            assert(l.shown() && l.scale==PanelStrip::kDefaultScale && feed.wanted && position_matches(p,l));
            p.toggle_compact();
        }
        p.toggle_strip(1);
        assert(!l.shown() && !feed.wanted && m.shown());
        p.toggle_strip(2);
        check(false);
        p.toggle_strip(1);
        assert(l.shown() && feed.wanted && !m.shown());
        p.toggle_strip(2);
        check(true);
        p.set_mini_mode(true);
        check(false);
        p.set_mini_mode(false);
        check(true);
        assert(!l.has_frame);
        p.toggle_strip(1);
        p.show(false);
        check(false);
        p.show(true);
        check(true);
        p.fold_for_effect();
        assert(!l.shown() && !feed.wanted && m.shown());
        p.show(false);
        check(false);
        auto original=p.hooks_.get_enabled;
        auto set=p.hooks_.set_enabled;
        bool full=true;
        p.hooks_.get_enabled=[&]{return full;};
        p.hooks_.set_enabled=[&](bool v){full=v;};
        p.show(true);
        assert(!l.shown() && !feed.wanted && m.shown());
        p.toggle_strip(1);
        check(true);
        assert(!full);
        p.show(false);
        p.hooks_.get_enabled=original;
        p.hooks_.set_enabled=set;
    }
    static void strips(OverlayControlPanel& p,LensFeed& feed,const std::filesystem::path& root) {
        auto& l=p.lens_;
        auto& m=p.marquee_;
        assert(l.window && m.window && p.folded_==0);
        auto position=[](HWND win) { RECT r{}; GetWindowRect(win,&r); return r; };
        l.place(); m.place();
        auto body=position(p.hwnd());
        geometry();
        // A short work area can park the panel and expose Raise at x=12.
        // The open grip between Raise and Dock must drag in either state.
        for(int x:{80,160,260}) {
            LPARAM xy=MAKELPARAM(body.left+x,body.top+45);
            assert(SendMessageW(p.hwnd(),WM_NCHITTEST,0,xy)==HTCAPTION);
        }
        LPARAM left=MAKELPARAM(body.left+12,body.top+45);
        assert(SendMessageW(p.hwnd(),WM_NCHITTEST,0,left)==(p.parked_?HTCLIENT:HTCAPTION));
        for(HWND win:{l.window,m.window}) {
            assert(GetWindowLongPtrW(win,GWL_EXSTYLE)&WS_EX_NOACTIVATE);
            assert(SendMessageW(win,WM_MOUSEACTIVATE,0,0)==MA_NOACTIVATE);
        }
        // The test stays off screen. Paint both owned windows to one synthetic DIB.
        auto render=[&](const char* file,bool parked=false) {
            if(root.empty()) return;
            const auto size=LensShape::fit(p.panel_width(),l.scale,2880,1142);
            int w=size.cx,glass_h=size.cy;
            int h=glass_h+(parked ? OverlayControlPanel::parked_h : p.panel_height()+PanelStrip::tape_h);
            HDC dc=CreateCompatibleDC(nullptr);
            BITMAPINFO bi{};
            bi.bmiHeader={sizeof(BITMAPINFOHEADER),w,-h,1,32,BI_RGB};
            void* pixels=nullptr;
            auto bmp=CreateDIBSection(dc,&bi,DIB_RGB_COLORS,&pixels,nullptr,0);
            assert(bmp && pixels);
            auto prev=SelectObject(dc,bmp);
            std::fill_n(static_cast<uint32_t*>(pixels),w*h,0x121b2a);
            const int inset=LensShape::anchor(w)-p.panel_width()/2;
            auto* pix=static_cast<uint32_t*>(pixels);
            l.art.draw(pix,w,glass_h,l.has_frame?&l.frame:nullptr);
            assert(l.art.artwork);
            for(int i=0;i<w*glass_h;++i) {
                unsigned inv=255-(pix[i]>>24);
                pix[i]+=((18*inv/255)<<16)|((27*inv/255)<<8)|(42*inv/255);
            }
            SetViewportOrgEx(dc,inset,glass_h,nullptr);
            const bool was_parked=p.parked_;
            p.parked_=parked;
            p.paint(dc);
            p.parked_=was_parked;
            SetViewportOrgEx(dc,inset,glass_h+p.panel_height(),nullptr);
            m.paint(dc,p.panel_width(),PanelStrip::tape_h);
            GdiFlush();
            for(int i=0;i<w*h;++i) pix[i]|=0xff000000;
            assert(overlay_extras::write_bgra_png_wic(root/file,static_cast<uint8_t*>(pixels),w,h,w*4));
            SelectObject(dc,prev);
            DeleteObject(bmp);
            DeleteDC(dc);
        };
        auto t=p.hooks_.get_telemetry();
        l.scale=1.0f;
        l.update(t,true);
        m.update(t,true);
        render("Logo.png");
        feed.request({-310,40,-310+base_w,40+base_h});
        auto landscape=[](int i,int j) {
            // Synthetic landscape in display coordinates.
            const int x=(i-50)/6+42, y=(j-20)/6+21;
            const uint32_t sky[]={0x191b4c,0x37346d,0x644082,0xad4c80,0xee706e,0xff9958,0xffc066};
            uint32_t c=sky[std::clamp((y-32)/3,0,6)];
            if((x*43+y*29)%89==0 && y<40) c=0xffe1cb;
            const int sun=(x-110)*(x-110)+(y-45)*(y-45);
            if(sun<43 && (y<46 || y%2)) c=0xfff6ae;
            const int ridge=38+std::min(std::abs(84-x),4+std::abs(70-x))*2/3;
            if(y>=ridge) c=y<ridge+2?0xffbea1:0x633363;
            if(y>49+int(4*std::sin(x*.17))) c=0x361e53;
            if(y>=54) c=std::abs(x-110)<(x+y*13)%8?0xff9b67:((x/5+y*13)%3?0x273362:0x50538a);
            for(int pine:{78,81,90,122,126}) {
                int dy=y-42-pine%9;
                if(dy>=0 && dy<16 && std::abs(x-pine)<=dy/4+(dy%4)/2) c=0x101832;
            }
            return c;
        };
        std::vector<uint32_t> rgb(768*384);
        for(int j=0;j<384;++j) for(int i=0;i<768;++i) rgb[j*768+i]=landscape(i,j);
        std::vector<uint8_t> bgra(rgb.size()*4);
        std::memcpy(bgra.data(),rgb.data(),bgra.size());
        feed.publish(bgra,768,384,-360,20,2,1.75f);
        l.tick(1000);
        const int center_x=base_w/2,center_y=base_h/2;
        const int center=(center_y+20)*768+center_x+50;
        assert(l.has_frame && l.frame.at(center_x,center_y)==(0xff000000|rgb[center]));
        render("Live.png");
        const auto enabled=p.hooks_.get_enabled;
        p.hooks_.get_enabled=[] { return false; };
        l.visible=true;
        p.update_strips();
        m.select_message();
        assert(m.message.find("Lens only")!=std::string::npos);
        render("LensOnly.png");
        render("Parked.png",true);
        if(!root.empty()) {
            const auto saved=l.frame;
            l.scale=2.5f;
            const auto size=LensShape::fit(p.panel_width(),l.scale,2880,1142);
            auto large=std::make_shared<std::vector<uint8_t>>(size_t(size.cx)*size.cy*4);
            for(int y=0;y<size.cy;++y) for(int x=0;x<size.cx;++x) {
                const auto color=landscape(x-size.cx/2+center_x+50,y-size.cy/2+center_y+20);
                std::memcpy(large->data()+4*(y*size.cx+x),&color,4);
            }
            l.frame.pixels=large;
            l.frame.area={0,0,size.cx,size.cy};
            l.frame.pitch=size.cx;
            l.frame.origin=0;
            assert(l.frame.at(size.cx/2,size.cy/2)==saved.at(center_x,center_y));
            render("LensOnly3x.png");
            render("Parked3x.png",true);
            l.frame=saved;
            l.scale=1;
        }
        l.visible=false;
        p.hooks_.get_enabled=enabled;
        m.update(t,true);
        m.select_message();
        assert(m.message.find("  ·  ")!=std::string::npos);
        m.advance();
        assert(m.slot==1);
        m.length=320;
        m.elapsed=2000;
        m.hovering=true;
        m.tick(2010);
        assert(m.scroll==0);
        m.hovering=false;
        m.tick(2050);
        assert(m.scroll>0);
        m.scroll=0;
        render("Lens.png");
        for(int pw:{284,396}) {
            const auto size=LensShape::fit(pw,1,2880,1200);
            int sw=size.cx,sh=size.cy;
            std::vector<uint32_t> buf(sw*sh+2,0x7ab00a);
            l.art.draw(buf.data()+1,sw,sh,&l.frame);
            const int cx=sw/2,cy=sh/2,row_center=cy*sw+cx;
            std::vector<uint32_t> reused(sw*sh);
            l.art.draw(reused.data(),sw,sh,nullptr);
            l.art.draw(reused.data(),sw,sh,&l.frame,false);
            assert(std::equal(reused.begin(),reused.end(),buf.begin()+1));
            std::vector<uint32_t> reflective(sw*sh);
            l.art.draw(reflective.data(),sw,sh,nullptr);
            l.art.draw(reused.data(),sw,sh,nullptr,false);
            assert(reused==reflective);
            assert(reflective[row_center]==0 && !l.art.bands.empty());
            int glints=0;
            for(auto px:reflective) if((px&0xffffff)==0xffffff) ++glints;
            assert(glints>=2);
            assert(buf.front()==0x7ab00a && buf.back()==0x7ab00a);
            // Only the aperture may change when a live frame arrives.
            for(int y=0;y<sh;++y) {
                auto aperture=LensArt::face(cx,y-cy,LensArt::radiusFor(sw));
                for(int x=0;x<sw;++x)
                    if(!aperture.contains(x)) assert(buf[1+y*sw+x]==reflective[y*sw+x]);
                    else assert(buf[1+y*sw+x]==LensArt::over(reflective[y*sw+x],l.frame.at(x,y)));
            }
            for(int x=cx-40;x<=cx+40;x++)
                assert(buf[1+cy*sw+x]==(0xff000000|rgb[(cy+20)*768+x+50]));
            assert(buf[1+cy*sw+cx+80]!=0);
        }
        l.tick(3000);
        assert(l.has_frame); // static capture has no time-based expiry
        auto prior=l.frame.sequence;
        l.tick(3010);
        assert(l.frame.sequence==prior);
        feed.request({-302,40,-302+base_w,40+base_h});
        l.tick(3020);
        assert(l.frame.at(center_x,center_y)==(0xff000000|rgb[center+8]));
        // Newly exposed pixels, including a jump with no overlap, are ready
        // without another frame. Out-of-capture pixels remain transparent.
        assert(l.frame.at(665,center_y)==(0xff000000|rgb[(center_y+20)*768+723]));
        feed.request({-360,20,-260,120});
        l.tick(3030);
        feed.request({40,126,140,226});
        l.tick(3040);
        assert(l.frame.at(0,0)==(0xff000000|rgb[106*768+400]));
        feed.request({-400,20,-300,120});
        l.tick(3050);
        assert(!l.frame.at(39,0) && l.frame.at(40,0)==(0xff000000|rgb[0]));
        feed.publish(bgra,768,384,-360,20,2,1.75f);
        l.tick(3055);
        assert(l.frame.at(40,0)==0xff000000);
        feed.invalidate();
        l.tick(3060);
        assert(!l.has_frame);
        l.scale=PanelStrip::kDefaultScale;
        SendMessageW(m.window,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(20,12));
        SendMessageW(m.window,WM_LBUTTONUP,0,MAKELPARAM(20,12));
        assert(m.slot==2);
        for(auto* part:{&l,&m}) {
            auto win=part->window;
            SendMessageW(win,WM_RBUTTONDOWN,0,0);
            assert(p.folded_==(part==&l?1:2));
            p.toggle_strip(p.folded_);
        }
        feed.clear();
        LensFeed::Sample sample;
        assert(!feed.read(sample));
    }

    static void set_lab(OverlayControlPanel& p,bool lab) {
        p.hooks_.history_lab=lab;
        p.reflow();
    }
    static void logical_size(OverlayControlPanel& p){
        assert(p.dashboard());
        p.panel_w_=p.logical_w_;
        p.panel_h_=p.logical_h_;
        p.buttons_.clear();
    }
    static void render_with_ticker(OverlayControlPanel& p,const std::filesystem::path& file,int slot,bool hovered) {
        auto& m=p.marquee_;
        const int prev_slot=m.slot, prev_scroll=m.scroll;
        const bool prev_hover=m.hovering;
        const auto t=p.hooks_.get_telemetry();
        m.slot=slot;
        m.scroll=0;
        m.hovering=hovered;
        m.update(t,!p.hooks_.get_enabled || p.hooks_.get_enabled());
        m.select_message();
        const int w=p.panel_width(), h=p.panel_height();
        const int th=p.dashboard() && p.logical_w_>0 ? std::max(1,MulDiv(PanelStrip::tape_h,w,p.logical_w_)) : PanelStrip::tape_h;
        HDC dc=CreateCompatibleDC(nullptr);
        BITMAPINFO info{};
        info.bmiHeader={sizeof(BITMAPINFOHEADER),w,-(h+th),1,32,BI_RGB};
        void* pixels=nullptr;
        HBITMAP bmp=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
        assert(bmp && pixels);
        auto previous=SelectObject(dc,bmp);
        p.paint(dc);
        SetViewportOrgEx(dc,0,h,nullptr);
        m.paint(dc,w,th);
        SetViewportOrgEx(dc,0,0,nullptr);
        GdiFlush();
        assert(m.length>0);
        auto* pix=static_cast<uint32_t*>(pixels);
        for(int i=0;i<w*(h+th);++i) pix[i]|=0xff000000;
        assert(overlay_extras::write_bgra_png_wic(file,static_cast<const uint8_t*>(pixels),w,h+th,w*4));
        SelectObject(dc,previous);
        DeleteObject(bmp);
        DeleteDC(dc);
        m.slot=prev_slot;
        m.scroll=prev_scroll;
        m.hovering=prev_hover;
        m.select_message();
    }
    static void check(OverlayControlPanel& p,const std::filesystem::path& file) {
        assert(p.shows_power()==(p.dashboard() || p.mini_mode_ || p.marquee_.shown() || (!p.compact_ && p.page_==OverlayControlPanel::BtnKind::Tools)));
        for(size_t i=0;i<p.buttons_.size();++i) {
            auto r=p.buttons_[i].rc;
            assert(r.left>=0 && r.top>=0 && r.right>r.left && r.bottom>r.top);
            assert(r.right<=p.panel_width() && r.bottom<=p.panel_height());
            for(size_t j=0;j<i;++j) {
                if(p.buttons_[i].text=="Dismiss" || p.buttons_[j].text=="Dismiss") continue;
                RECT overlap;
                if(IntersectRect(&overlap,&r,&p.buttons_[j].rc))
                    std::fprintf(stderr,"Overlap %s/%s at %ld,%ld\n",p.buttons_[i].text.c_str(),p.buttons_[j].text.c_str(),overlap.left,overlap.top);
                assert(!IntersectRect(&overlap,&r,&p.buttons_[j].rc));
            }
        }
        const int w=p.panel_width(), h=p.panel_height();
        HDC dc=CreateCompatibleDC(nullptr);
        BITMAPINFO info{};
        info.bmiHeader={sizeof(BITMAPINFOHEADER),w,-h,1,32,BI_RGB};
        void* pixels=nullptr;
        HBITMAP bmp=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
        assert(bmp && pixels);
        auto previous=SelectObject(dc,bmp);
        p.paint(dc);
        GdiFlush();
        auto grab=p.grab_point();
        assert(grab.x>0 && grab.x<w && grab.y>0 && grab.y<h && p.grab_safe(grab));
        if(p.dashboard()) {
            const auto* data=static_cast<const uint32_t*>(pixels);
            auto rail=[&](int x,int y) { assert((data[y*w+x]&0xffffff)==0x47535d); };
            for(int x=0;x<w;++x) {rail(x,0);rail(x,h-1);}
            for(int y=0;y<h;++y) {rail(0,y);rail(w-1,y);}
            for(int x:{1,w-2}) for(int y:{1,h-2})
                assert((data[y*w+x]&0xffffff)==0x15171a);
        }
        if(!file.empty()) assert(overlay_extras::write_bgra_png_wic(file,
            static_cast<const uint8_t*>(pixels),w,h,w*4));
        SelectObject(dc,previous);
        DeleteObject(bmp);
        DeleteDC(dc);
    }
    // Exercise PanelStrip::step_anim() across undersized, exact-size (cw==anim_src_w_), and
    // spring-overshoot (cw>anim_src_w_) dimensions to guard against the 0xC0000005 OOB read!
    static void test_step_anim_bounds() {
        HWND owner = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"AnimOwner",
                                     WS_POPUP, 100, 320, 420, 260, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        assert(owner);
        PanelStrip strip;
        strip.create(owner, true, nullptr, nullptr, nullptr);
        strip.animate_lens = true;
        strip.optical_lens = true;
        strip.set_logo_anchor(nullptr, {90, 290, 206, 380});
        strip.visible = true;
        strip.anim_src_w_ = 380;
        strip.anim_src_h_ = 220;
        strip.anim_src_pixels_.assign(size_t(380) * 220, 0xff4488ccu);
        strip.anim_from_ = {90, 290, 206, 380};
        strip.anim_to_ = {120, 100, 500, 320};
        strip.anim_dur_ms_ = 290.0;
        strip.anim_is_open_ = true;
        strip.anim_closing_ = false;
        strip.anim_active_ = true;
        const double now = strip.qpc_now_ms();
        // Step through 40 points including exact-match and spring overshoot > 1.0!
        for (int k = 0; k <= 40; ++k) {
            strip.anim_active_ = true;
            strip.anim_start_ms_ = now - (289.0 * double(k) / 40.0);
            strip.step_anim();
        }
        // Also test exact equal-rect open (cw == anim_src_w_ & ch == anim_src_h_ on frame 0!)
        strip.anim_from_ = strip.anim_to_;
        strip.anim_active_ = true;
        strip.anim_start_ms_ = now - 145.0;
        strip.step_anim();
        // Complete animation cleanly
        strip.anim_active_ = true;
        strip.anim_start_ms_ = now - 350.0;
        strip.step_anim();
        assert(!strip.anim_active_);
        strip.destroy();
        DestroyWindow(owner);
    }
};
}

int wmain(int argc,wchar_t** argv) {
    using namespace unified_panel;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    if(argc==2 && std::wstring(argv[1])==L"--drag-clock") {
        PanelProbe::drag_clock();
        CoUninitialize();
        return 0;
    }
    if(argc==2 && std::wstring(argv[1])==L"--bench") {
        PanelProbe::benchmark();
        CoUninitialize();
        return 0;
    }
    OverlayControlPanel p;
    LensFeed feed;
    PanelHooks hooks;
    bool stall=true;
    hooks.get_stall=[&]{return stall;};
    hooks.set_stall=[&](bool on){stall=on;};
    auto route=hexen::Output::Auto;
    auto updates=hexen::Rate::Full;
    bool prediction=false, gpu=false;
    bool capable=true,bundle=false,tiles=true;
    hooks.can_refine=[&]{return bundle && capable;};
    hooks.refine_tiles=[&]{return tiles;};
    hooks.toggle_tiles=[&]{tiles=!tiles;};
    hooks.can_auto_output=[&]{return capable;};
    hooks.can_frame_gen=[&]{return capable;};
    hooks.can_hdr=[&]{return capable;};
    hooks.output=[&]{return route;};
    hooks.toggle_output=[&]{route=hexen::next_output(route);};
    hooks.active_output=[&]{return std::string(hexen::active_output(gpu,route==hexen::Output::Auto));};
    hooks.gpu_active=[&]{return gpu;};
    hooks.effect_rate=[&]{return updates;};
    hooks.cycle_rate=[&]{updates=hexen::next_rate(updates);};
    hooks.predict_effect=[&]{return prediction;};
    hooks.toggle_prediction=[&]{prediction=!prediction;};
    assert(hooks.folded_strips==0);
    for(int saved=0;saved<4;++saved) {
        assert(startup_folds(saved)==(saved&2));
        assert(startup_folds(saved,true)==(saved|1));
    }
    hooks.lens_feed=&feed;
    using Profile=overlay_extras::AppProfileEntry;
    auto profile=Profile::from_json(overlay_extras::Json::object());
    assert(profile.local_motion && profile.surface_lock==1 && profile.white_point_mode==1 && profile.white_point_pct==100);
    assert(!profile.history.family[0].enabled && profile.history.family[0].percent==25);
    profile.surface_lock=2;
    profile.white_point_mode=2;
    profile.white_point_pct=118;
    profile.history.family[0]={true,50};
    profile.history.family[1]={false,75};
    auto profile_rt=Profile::from_json(profile.to_json());
    assert(profile_rt.surface_lock==2 && profile_rt.white_point_mode==2 && profile_rt.white_point_pct==118);
    auto restored=profile_rt.history;
    // WhitePointAnchorTracker stability, 1-frame flash suppression, 2-frame scene cut, and slew rate bound
    {
        overlay_extras::WhitePointAnchorTracker wp;
        constexpr int gw=64, gh=36;
        std::vector<float> px(size_t(gw)*gh*3, 0.45f);
        assert(std::fabs(wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{0,100},0.0) - 1.0f) < 1e-5f);
        assert(std::fabs(wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{2,120},16.0) - 1.20f) < 1e-5f);
        wp.reset();
        // Neutral mid-key scene -> exact 1.000f
        assert(std::fabs(wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},50.0) - 1.0f) < 1e-5f);
        wp.reset();
        // High-key bright frame -> snaps > 1.05 on first primed frame
        std::fill(px.begin(), px.end(), 0.96f);
        const float w_hi = wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},100.0);
        assert(w_hi > 1.05f && w_hi <= 1.32f);
        // Minor brightness ripple within deadband -> 0.0 jitter!
        std::fill(px.begin(), px.end(), 0.95f);
        const float w_hi2 = wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},116.7);
        assert(w_hi2 == w_hi);
        // Single-frame flash/dark spike -> suppressed (0 delta!)
        std::fill(px.begin(), px.end(), 0.18f);
        const float w_flash = wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},133.3);
        assert(w_flash == w_hi);
        // Back to previous scene on next frame -> zero disturbance
        std::fill(px.begin(), px.end(), 0.95f);
        const float w_recover = wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},150.0);
        assert(w_recover == w_hi);
        // 2-frame sustained dark scene cut -> ramps smoothly toward dark anchor (< 0.95 without 1-frame snap)
        std::fill(px.begin(), px.end(), 0.18f);
        float w_dark = wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},166.7);
        assert(w_dark == w_hi); // 1st cut frame held
        for (int k = 2; k <= 25; ++k) {
            const float prev_d = w_dark;
            w_dark = wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},166.7 + (k - 1) * 16.67);
            assert(w_dark <= prev_d + 1e-6f);
        }
        assert(w_dark < 0.95f && w_dark >= 0.78f);
        // Slew rate during normal steady drift is bounded <= 0.08/s (+ float tol)
        wp.reset();
        std::fill(px.begin(), px.end(), 0.45f);
        const float w0 = wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},200.0);
        std::fill(px.begin(), px.end(), 0.65f);
        // Not a >0.22 p50 jump, shift p985 via bright pixels for moderate drift below scene-cut threshold
        for (size_t i = 0; i < px.size(); i += 15) { px[i] = 0.99f; px[i+1] = 0.99f; px[i+2] = 0.99f; }
        const float w1 = wp.evaluate(px.data(),gw,gh,0,0,gw,gh,{1,100},216.67);
        assert(std::fabs(w1 - w0) <= 0.08f * (16.67f / 1000.0f) + 1e-5f);

        // Parity vs independent scalar histogram reference across non-multiple-of-4 size,
        // cropped sub-rect, gradients, >1.0 HDR peaks, and negative scRGB values.
        constexpr int ogw = 67, ogh = 39;
        const int off_x = 3, off_y = 2, fit_w = 59, fit_h = 33;
        std::vector<float> hdr_px(size_t(ogw) * ogh * 3);
        auto scalar_ref_eval = [&](overlay_extras::WhitePointAnchorTracker& ref_st, double ts) {
            const int mx = std::max(0, fit_w / 12), my = std::max(0, fit_h / 12);
            const int x0 = std::clamp(off_x + mx, 0, ogw - 1);
            const int x1 = std::clamp(off_x + fit_w - mx, x0 + 1, ogw);
            const int y0 = std::clamp(off_y + my, 0, ogh - 1);
            const int y1 = std::clamp(off_y + fit_h - my, y0 + 1, ogh);
            uint32_t hist[256]{};
            uint32_t total = 0, bright = 0;
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    const float* p = hdr_px.data() + (size_t(y) * ogw + x) * 3;
                    const float peak = std::max({p[0], p[1], p[2]});
                    ++hist[std::clamp(int(peak * 255.0f + 0.5f), 0, 255)];
                    if (peak >= 0.88f) ++bright;
                    ++total;
                }
            }
            auto qbin = [&](double q) {
                const double tgt = q * double(total);
                uint32_t acc = 0;
                for (int b = 0; b < 256; ++b) {
                    const uint32_t prev = acc;
                    acc += hist[b];
                    if (double(acc) >= tgt) {
                        const double frac = (hist[b] > 0) ? (tgt - double(prev)) / double(hist[b]) : 0.0;
                        return float(std::clamp(double(b) - 0.5 + frac, 0.0, 255.0) / 255.0);
                    }
                }
                return 1.0f;
            };
            const float p50 = qbin(0.50), p985 = qbin(0.985), bf = float(bright) / float(total);
            float wt = 1.0f;
            if (p985 > 0.86f || bf > 0.04f)
                wt = std::clamp(1.0f + 0.75f * std::max(0.0f, p985 - 0.86f) + 0.55f * std::max(0.0f, bf - 0.04f), 1.00f, 1.32f);
            else if (p985 < 0.74f && p50 < 0.28f) {
                const float db = std::clamp((0.74f - p985) * 10.0f, 0.0f, 1.0f) * std::clamp((0.28f - p50) * 12.5f, 0.0f, 1.0f);
                wt = 1.0f + db * (std::clamp(p985 / 0.76f, 0.78f, 1.00f) - 1.0f);
            }
            if (!ref_st.primed) {
                ref_st.smoothed_wp = wt; ref_st.prev_p50 = p50; ref_st.primed = true;
            } else {
                const double dt = (ref_st.last_eval_ms > 0.0) ? std::clamp(ts - ref_st.last_eval_ms, 1.0, 250.0) : 16.67;
                if (ref_st.prev_p50 >= 0.0f && std::fabs(p50 - ref_st.prev_p50) > 0.22f) {
                    if (++ref_st.cut_streak >= 2) { ref_st.cut_settle_ms = 500.0; ref_st.prev_p50 = p50; ref_st.cut_streak = 0; }
                } else { ref_st.cut_streak = 0; ref_st.prev_p50 = p50; }
                if (ref_st.cut_streak != 1) {
                    float alpha, max_step;
                    if (ref_st.cut_settle_ms > 0.0) {
                        ref_st.cut_settle_ms = std::max(0.0, ref_st.cut_settle_ms - dt);
                        alpha = 1.0f - std::exp(-float(dt) / 180.0f);
                        max_step = 1.20f * float(dt * 0.001);
                    } else {
                        const float diff = std::fabs(wt - ref_st.smoothed_wp);
                        if (!ref_st.tracking_active && diff > 0.012f) ref_st.tracking_active = true;
                        else if (ref_st.tracking_active && diff < 0.0005f) ref_st.tracking_active = false;
                        alpha = ref_st.tracking_active ? (1.0f - std::exp(-float(dt) / 1600.0f)) : 0.0f;
                        max_step = 0.08f * float(dt * 0.001);
                    }
                    const float step = std::clamp((wt - ref_st.smoothed_wp) * alpha, -max_step, max_step);
                    ref_st.smoothed_wp = std::clamp(ref_st.smoothed_wp + step, 0.78f, 1.32f);
                }
            }
            ref_st.last_eval_ms = ts;
            return ref_st.smoothed_wp;
        };
        overlay_extras::WhitePointAnchorTracker wp_actual, wp_ref;
        for (int frame = 0; frame < 6; ++frame) {
            for (int y = 0; y < ogh; ++y) {
                for (int x = 0; x < ogw; ++x) {
                    const size_t idx = (size_t(y) * ogw + x) * 3;
                    const float u = float(x) / float(ogw - 1);
                    const float v = float(y) / float(ogh - 1);
                    if (frame % 2 == 0) {
                        // Mix negative scRGB, dark shadow, midtones, and >1.0 HDR highlights
                        hdr_px[idx + 0] = -0.35f + 2.45f * u;
                        hdr_px[idx + 1] = -0.20f + 1.65f * v;
                        hdr_px[idx + 2] = 0.15f + 1.10f * u * v;
                    } else {
                        hdr_px[idx + 0] = -0.40f + 0.65f * u;
                        hdr_px[idx + 1] = -0.15f + 0.45f * v;
                        hdr_px[idx + 2] = 0.05f + 0.25f * (1.0f - u);
                    }
                }
            }
            const double ts = 100.0 + frame * 16.67;
            const float a_val = wp_actual.evaluate(hdr_px.data(), ogw, ogh, off_x, off_y, fit_w, fit_h, {1, 100}, ts);
            const float r_val = scalar_ref_eval(wp_ref, ts);
            assert(std::fabs(a_val - r_val) < 1e-6f);
        }
        // Step 2 tracker unsticking: after a bright window pushes W > 1.05, returning to mid-room
        // must bring W back under 1.001 within 15 seconds (0.0005 stop deadband, not 0.005).
        {
            overlay_extras::WhitePointAnchorTracker unstick;
            constexpr int tw = 40, th = 24;
            std::vector<float> mid(size_t(tw) * th * 3, 0.40f);
            std::vector<float> win = mid;
            for (int i = 0; i < (tw * th) / 20; ++i) {
                const int idx = (th / 2 * tw + (tw / 4) + (i % (tw / 2))) * 3;
                win[size_t(idx) + 0] = 0.98f;
                win[size_t(idx) + 1] = 0.98f;
                win[size_t(idx) + 2] = 0.98f;
            }
            double t = 0.0;
            float w = unstick.evaluate(mid.data(), tw, th, 0, 0, tw, th, {1, 100}, t);
            assert(std::fabs(w - 1.0f) < 1e-4f);
            for (int f = 0; f < 300; ++f) {
                t += 16.67;
                w = unstick.evaluate(win.data(), tw, th, 0, 0, tw, th, {1, 100}, t);
            }
            assert(w > 1.04f);
            // Window leaves -> 15 s (900 frames at 60 Hz)
            for (int f = 0; f < 900; ++f) {
                t += 16.67;
                w = unstick.evaluate(mid.data(), tw, th, 0, 0, tw, th, {1, 100}, t);
            }
            assert(w < 1.001f);
            // Verify LastNpuInput invalidates on Boost change when wp_active == true, ignores when Off
            std::vector<float> p(12, 0.5f);
            overlay_extras::LastNpuInput key{0, 1, 1000, 1350, true, false};
            assert(key.matches(0, 1, p, p, 1000, 1350, true, false));
            assert(!key.matches(0, 1, p, p, 1000, 1750, true, false));
            overlay_extras::LastNpuInput key_off{0, 1, 1000, 1350, false, false};
            assert(key_off.matches(0, 1, p, p, 1000, 1750, false, false));
        }
    }
    // ElasticSyncController fit-streak & 90-frame miss cooldown
    {
        overlay_extras::ElasticSyncController es;
        for (int i=0; i<4; ++i) es.observe_capture(i * 16.67);
        es.observe_work(0, 9.5, 1.0); // fits with tight margin (9.5+3.2 > avail ~12.0), fit_streak=1
        assert(es.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Cool, 0.0) == 0.0);
        es.observe_work(0, 9.5, 1.0);
        es.observe_work(0, 9.5, 1.0); // fit_streak=3 -> allowed
        assert(es.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Cool, 0.0) > 0.0);
        es.observe_wait_result(false); // miss -> 90-frame cooldown
        assert(es.cooldown_frames == 90);
        assert(es.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Cool, 0.0) == 0.0);
    }
    assert(restored.family[0].enabled && restored.family[0].percent==50);
    assert(!restored.family[1].enabled && restored.family[1].percent==75);
    auto bad=profile.to_json();
    bad["neural_history"]["a"]["percent"]=101;
    bad["neural_history"]["b"]["enabled"]="yes";
    restored=Profile::from_json(bad).history;
    for(auto c:restored.family) assert(!c.enabled && c.percent==25);
    int history_mode=0,history_mix=25,history_changes=0;
    hooks.get_history=[&] {return std::make_pair(history_mode,history_mix);};
    hooks.set_history=[&](int mode,int pct) {
        history_mode=mode; history_mix=pct; ++history_changes;
    };
    hooks.history_map=[] {
        std::vector<float> map(48*24);
        for(int i=0;i<48*24;++i) map[i]=(i%48)/47.f;
        return map;
    };
    int folds=0;
    hooks.save_folds=[&](int mask){folds=mask;};
    PanelTelemetry t;
    t.fresh_hz=53; t.suppressed_pct=0.8; t.fps=117; t.npu_ms=16.7; t.total_ms=7.1; t.npu_hz=52; t.active_tops=37.5;
    t.sustained_tops=31.5; t.npu_watts=4.3; t.soc_watts=38.7; t.ac=1; t.battery=80;
    t.width=2880; t.height=1800; t.zero_copy_ion=true;
    t.capture_status="Window WGC - live"; t.capture_detail="Window WGC   frame 3 ms   present 5 ms   1 ms min";
    t.capture_target="Display 1"; t.current_app_exe="Example.exe";
    t.foveated_preset=9; t.pair_grids="384>512"; t.pair_center="448";
    hooks.get_telemetry=[&]{return t;};
    hooks.get_local_motion=[] {return true;}; hooks.set_local_motion=[](bool){};
    hooks.get_deadline=[] {return 0;}; hooks.set_deadline=[](int){};
    hooks.get_enabled=[] {return false;}; hooks.get_native=[] {return true;};
    hooks.get_strength=[] {return 80;}; hooks.get_boost=[] {return 1.35f;};
    int hdr_mode_val = 0;
    hooks.get_hdr_mode=[&] {return hdr_mode_val;};
    hooks.cycle_hdr_mode=[&] {hdr_mode_val = (hdr_mode_val + 1) % 3;};
    {
        overlay_extras::AppProfileEntry ap;
        ap.hdr_mode = 1;
        auto ap_j = ap.to_json();
        assert(ap_j["hdr_mode"] == "on");
        auto ap_rt = overlay_extras::AppProfileEntry::from_json(ap_j);
        assert(ap_rt.hdr_mode == 1);
        ap.hdr_mode = 2;
        assert(overlay_extras::AppProfileEntry::from_json(ap.to_json()).hdr_mode == 2);
        ap.hdr_mode = 0;
        assert(overlay_extras::AppProfileEntry::from_json(ap.to_json()).hdr_mode == 0);
        assert(overlay_extras::AppProfileEntry::from_json(nlohmann::json{{"hdr_mode", 1}}).hdr_mode == 1);
    }
    bool single=false,frame_gen=false;
    hooks.sync_frame_gen=[&] { return frame_gen; };
    hooks.toggle_frame_gen=[&] { frame_gen=!frame_gen; };
    hooks.get_sync=[&] {return single;};
    hooks.get_family=[&] {return single ? 1 : 0;};
    hooks.get_preset=[&] {return single ? (t.foveated_preset<0 ? 1 : 3) : 9;};
    foveated::Settings focus{true};
    focus.pair=foveated::Pair::Balanced;
    hooks.get_foveation=[&] {return focus;};
    hooks.set_foveation=[&](auto s) {focus=s;};
    auto saved=overlay_extras::foveation_json(focus);
    for (const auto* value:{"step","invalid"}) {
        saved["single"]=value;
        assert(overlay_extras::read_foveation({{"foveation",saved}}).single==foveated::Single::Step);
    }
    saved.erase("single");
    assert(overlay_extras::read_foveation({{"foveation",saved}})==focus);
    std::vector<LadderPreset> presets;
    for (auto [a,b]:std::vector<std::pair<int,int>>{{320,0},{384,0},{448,0},{512,0},{640,0},
            {320,320},{320,384},{384,384},{384,512},{512,512},{384,640},{512,640}}) {
        auto index=[](int w){return w==640?4:(w-320)/64;};
        LadderPreset item;
        item.is_2x=b!=0; item.pass1_idx=index(a); item.pass2_idx=b?index(b):-1;
        item.grid={a,a==320?192:a==384?224:a==448?256:a==512?288:360};
        item.res_label=std::to_string(item.grid.w)+"x"+std::to_string(item.grid.h);
        item.label=item.short_label=(b?"2x ":"1x ")+std::to_string(a)+(b && a!=b?">"+std::to_string(b):"");
        presets.push_back(item);
    }
    const int preview[]={5,7,7,9,10,5,6,7,8,9,10,11};
    for(int i=0;i<int(presets.size());++i) assert(lens_preset(presets,i)==preview[i]);
    p.create(GetModuleHandleW(nullptr),presets,{{"b","Preset B"},{"a","Preset A"},
           {"b4k","Preset B 4K"},{"a4k","Preset A 4K"}},std::move(hooks),false);
    assert(p.hwnd());
    PanelProbe::parking(p);
    p.toggle_compact();
    PanelProbe::parking(p);
    p.toggle_compact();
    if(argc==3 && std::wstring(argv[2])==L"--live") PanelProbe::visible_strips(p,feed);
    auto click=[&](const char* name) {
        RECT r{};
        if(!p.find_button(name,r)) std::fprintf(stderr,"Missing control: %s\n",name);
        assert(p.find_button(name,r));
        auto pt=MAKELPARAM((r.left+r.right)/2,(r.top+r.bottom)/2);
        SendMessageW(p.hwnd(),WM_LBUTTONDOWN,MK_LBUTTON,pt);
        SendMessageW(p.hwnd(),WM_LBUTTONUP,0,pt);
    };
    auto render=[&](std::string name) {
        std::filesystem::path file;
        if(argc==2) file=std::filesystem::path(argv[1])/(name+".png");
        PanelProbe::check(p,file);
    };
    const int height=p.panel_height();
    RECT sync{};
    assert(p.find_sync_checkbox_rect(sync));
    for(auto name:{"Presets","Image","Fovea","Tools","Capture","Models"}) {
        click(name);
        RECT same{};
        assert(p.find_sync_checkbox_rect(same) && EqualRect(&sync,&same));
        assert(p.panel_height()==height && height<=542);
        if (std::string(name)=="Image") {
            RECT hb{}, wb{}, sb{}, pw{}, tn{}, st{};
            assert(p.find_button("HDR", hb));
            assert(p.find_button("White point", wb));
            assert(p.find_button("Surface lock", sb));
            assert(p.find_button("Paper white", pw));
            assert(p.find_button("Tone", tn));
            assert(p.find_button("Structure", st));
            const auto sig0 = p.debug_paint_signature();
            click("HDR"); assert(hdr_mode_val == 1);
            assert(p.debug_paint_signature() != sig0);
            click("HDR"); assert(hdr_mode_val == 2);
            click("HDR"); assert(hdr_mode_val == 0);
            assert(p.debug_paint_signature() == sig0);
        }
        if (std::string(name)=="Fovea") {
            click("1x 320");
            click("Reset center and views");
            assert(focus.single==foveated::Single::Grid320 && focus.pair==foveated::Pair::Balanced);
            auto config=overlay_extras::foveation_json(focus);
            assert(overlay_extras::read_foveation({{"foveation",config}})==focus);
            const auto previous=t;
            single=true;
            t.foveated_preset=0;
            t.pair_grids.clear();
            t.pair_center.clear();
            t.protected_center="51% x 46%";
            render("Single");
            PanelProbe::strips(p,feed,argc==2?std::filesystem::path(argv[1]):std::filesystem::path{});
            single=false;
            t=previous;
            click("1x 384");
            assert(focus.single==foveated::Single::Grid384);
            click("1x 640+");
            assert(focus.single==foveated::Single::Super640);
            auto cfg800=overlay_extras::foveation_json(focus);
            assert(cfg800["single"]=="800" && overlay_extras::read_foveation({{"foveation",cfg800}}).single==foveated::Single::Super640);
            click("1x Step");
        }
        if (std::string(name)=="Tools") {
            const auto before=p.debug_paint_signature();
            t.sustained_tops=0;
            assert(before!=p.debug_paint_signature());
            render("IdlePower");
            click("Neural history"); assert(history_mode==4 && history_mix==25);
            for(const int strength:{50,75,100,25}) {
                click((std::to_string(strength)+"%").c_str());
                assert(history_mode==4 && history_mix==strength);
            }
            click("Neural history"); assert(history_mode==0 && history_mix==25);
            click("50%"); assert(history_mode==0 && history_mix==50);
            click("Neural history"); assert(history_mode==4 && history_mix==50);
            click("25%");
            click("History map"); render("History");
            click("History map");
            PanelProbe::set_lab(p,true);
            click("History mode"); assert(history_mode==5);
            click("History strength"); assert(history_mix==50);
            int changes=history_changes;
            click("Reset history"); assert(history_changes==changes+1 && history_mode==5);
            render("Lab");
            PanelProbe::set_lab(p,false);
            history_mode=4;
            history_mix=25;
            t.sustained_tops=31.5;
            const auto previous=t;
            t.foveated_preset=-1;
            single=true;
            render("ToolsSync");
            p.toggle_compact();
            render("CompactSync");
            p.toggle_compact();
            single=false;
            t=previous;
        }
        render(name);
        if(std::string(name)!="Models") {
            auto before=p.debug_paint_signature();
            click(name);
            assert(before==p.debug_paint_signature());
        }
    }
    click("Preset B");
    RECT tile{};
    assert(p.find_button("512",tile));
    click("Lens"); assert(folds==0);
    click("Float"); assert(p.find_button("Dock",tile));
    click("Dock"); assert(p.find_button("Float",tile));
    click("Lens"); assert(folds==1);
    click("Ticker"); assert(folds==3);
    render("Folded");
    click("Compact"); render("Compact");
    click("Neural history"); assert(history_mode==0);
    click("Neural history"); assert(history_mode==4 && history_mix==25);
    click("Lens"); assert(folds==2);
    click("Ticker"); assert(folds==0);
    p.set_mini_mode(true); render("Pill");
    p.set_mini_mode(false);
    click("Capture");
    assert(!p.is_compact() && p.find_button("Retry capture",tile));
    click("Stall-aware refresh");
    assert(!stall);
    click("Stall-aware refresh");
    assert(stall);
    assert(!p.find_button("Prediction",tile));
    click("Output"); assert(route==hexen::Output::Compatible);
    capable=false;
    click("Output"); assert(route==hexen::Output::Compatible);
    render("Compatibility");
    capable=true;
    click("Output"); assert(route==hexen::Output::Auto);
    gpu=true;
    render("Hybrid");
    click("Neural rate"); assert(updates==hexen::Rate::Adaptive);
    click("Prediction"); assert(prediction);
    render("AdaptiveRate");
    single=true;
    click("Image"); click("Capture");
    assert(!p.find_button("Prediction",tile) && !p.find_button("Neural rate",tile));
    capable=false;
    click("Sync frame gen"); assert(!frame_gen);
    capable=true;
    click("Sync frame gen"); assert(frame_gen && prediction);
    render("SyncFrameGen");
    single=false;
    click("Image"); click("Capture");
    assert(p.find_button("Prediction",tile) && !p.find_button("Sync frame gen",tile));
    assert(!p.find_button("Tiles",tile));
    bundle=true;
    click("Neural rate"); assert(updates==hexen::Rate::AdaptiveHalf);
    assert(p.find_button("Tiles",tile));
    click("Tiles"); assert(!tiles);
    render("HalfPlus");
    capable=false;
    click("Tiles"); assert(!tiles);
    capable=true;
    click("Neural rate"); assert(updates==hexen::Rate::Full && !p.find_button("Prediction",tile));
    p.destroy();
    std::vector<ModelFamilyTab> list;
    for(int i=0;i<21;++i) list.push_back({"bundle","Model "+std::to_string(i)});
    PanelHooks many;
    many.folded_strips=3;
    int chosen=9;
    many.get_family=[&] {return chosen;};
    many.set_family=[&](int i) {chosen=i;};
    p.create(GetModuleHandleW(nullptr),presets,list,std::move(many),false);
    assert(PanelProbe::folds(p)==3);
    click("Models");
    assert(p.find_button("Model 9",tile) && !p.find_button("Model 0",tile));
    click("Previous"); click("Previous");
    assert(p.find_button("Model 0",tile));
    for(int i=0;i<6;++i) {
        click("Next");
        assert(p.panel_height()==height);
        PanelProbe::check(p,{});
    }
    click("Model 20");
    assert(chosen==20 && p.find_button("512",tile));
    p.destroy();
    PanelHooks live;
    live.folded_strips=3;
    live.lens_feed=&feed;
    bool warp_on=true, warp_available=true, enabled=true, need_lock=false;
    int lock_clicks=0;
    live.can_framewarp=[&]{return warp_available;};
    live.framewarp=[&]{return warp_on;};
    live.toggle_framewarp=[&]{warp_on=!warp_on;};
    live.framewarp_status=[] {return std::string("Needs a steady 30 FPS pan at 120 Hz");};
    live.set_enabled=[&](bool v){enabled=v;};
    live.output=[&]{return route;};
    live.set_renderer=[&](auto o){route=o;};
    live.active_output=[&] {return std::string(single?"DX11  CPU / padded":"DX11  Hybrid / opaque DXGI");};
    live.renderer_reason=[&] {return std::string(single?"Switch to Native Async and a manual 320 to 384 pair for DX12.":"");};
    live.needs_window_lock=[&]{return need_lock;};
    live.lock_game_window=[&]{++lock_clicks; need_lock=false;};
    live.effect_rate=[&]{return updates;};
    live.set_rate=[&](auto r){updates=r;};
    live.get_sync=[&]{return single;};
    live.set_sync=[&](bool s){single=s;};
    live.sync_frame_gen=[&]{return frame_gen;};
    live.toggle_frame_gen=[&]{frame_gen=!frame_gen;};
    live.get_local_motion=[] {return true;};
    bool live_direct_drive = true;
    live.get_direct_drive=[&]{return live_direct_drive;};
    live.set_direct_drive=[&](bool v){live_direct_drive=v;};
    live.get_family=[] {return 0;};
    int selected_grid=6;
    live.get_preset=[&] {return selected_grid;};
    live.set_preset=[&](int i){selected_grid=i;};
    live.get_enabled=[&] {return enabled;};
    live.get_telemetry=[&]{return t;};
    live.gpu_active=[&] {return !single;};
    live.can_refine=[] {return true;};
    live.refine_tiles=[] {return false;};
    live.toggle_tiles=[] {};
    overlay_extras::ImageTuning live_img{100, 100, 100, 0};
    int live_tone = 100, live_struct = 100, live_boost_idx = 1;
    int live_wp_mode = 1, live_wp_pct = 100, live_sl = 1, live_hdr = 0, live_xray = 0, live_coop = 0;
    int live_snaps = 0, live_hist_mode = 4, live_hist_mix = 25;
    bool live_hud = true, live_native = true, live_stall = true, live_auto = false;
    foveated::Settings live_focus{false};
    live_focus.pair = foveated::Pair::Balanced;
    static constexpr float kLiveBoosts[4] = {1.00f, 1.35f, 1.75f, 0.75f};
    live.get_image = [&] { return live_img; };
    live.set_image = [&](overlay_extras::ImageTuning im) { live_img = im; };
    live.get_nr_tone = [&] { return live_tone; };
    live.set_nr_tone = [&](int v) { live_tone = v; };
    live.get_nr_structure = [&] { return live_struct; };
    live.set_nr_structure = [&](int v) { live_struct = v; };
    live.get_boost = [&] { return kLiveBoosts[live_boost_idx]; };
    live.cycle_boost = [&] { live_boost_idx = (live_boost_idx + 1) % 4; };
    live.get_look_preset = [&] { return hexen::look::match_preset(live_tone, live_struct, live_boost_idx, live_img); };
    live.set_look_preset = [&](int idx) {
        if (idx < 0 || idx >= int(hexen::look::kPresets.size())) return;
        const auto& lp = hexen::look::kPresets[size_t(idx)];
        live_tone = lp.tone_pct; live_struct = lp.structure_pct;
        live_boost_idx = lp.boost_idx; live_img = lp.image;
    };
    live.cycle_look_preset = [&] { live.set_look_preset(hexen::look::next_preset_index(live.get_look_preset())); };
    live.reset_image_extras = [&] { live_tone = 100; live_struct = 100; live_wp_mode = 0; live_wp_pct = 100; live_sl = 1; };
    live.get_white_point = [&] { return std::make_pair(live_wp_mode, live_wp_pct); };
    live.cycle_white_point = [&] { live_wp_mode = (live_wp_mode + 1) % 3; };
    live.set_white_point_pct = [&](int v) { live_wp_pct = v; live_wp_mode = 2; };
    live.get_hdr_mode = [&] { return live_hdr; };
    live.cycle_hdr_mode = [&] { live_hdr = (live_hdr + 1) % 3; };
    live.get_hud_guard = [&] { return live_hud; };
    live.set_hud_guard = [&](bool v) { live_hud = v; };
    live.get_surface_lock = [&] { return live_sl; };
    live.cycle_surface_lock = [&] { live_sl = (live_sl + 1) % 3; };
    live.get_native = [&] { return live_native; };
    live.set_native = [&](bool v) { live_native = v; };
    live.get_auto_preset = [&] { return live_auto; };
    live.set_auto_preset = [&](bool v) { live_auto = v; };
    live.get_foveation = [&] { return live_focus; };
    live.set_foveation = [&](foveated::Settings s) { live_focus = s; };
    live.get_history = [&] { return std::make_pair(live_hist_mode, live_hist_mix); };
    live.set_history = [&](int m, int pct) { live_hist_mode = m; live_hist_mix = pct; };
    live.history_map = [] {
        std::vector<float> m(48 * 24);
        for (int i = 0; i < 48 * 24; ++i) m[size_t(i)] = (i % 48 == 12) ? 0.0f : float(i % 48) / 47.0f;
        return m;
    };
    live.get_stall = [&] { return live_stall; };
    live.set_stall = [&](bool v) { live_stall = v; };
    live.set_wgc_policy = [&](int v) { t.wgc_policy = v; };
    live.capture = [&](HexEnTray::Action a) {
        if (a >= HexEnTray::AutoCapture && a <= HexEnTray::Duplication) t.capture_mode = int(a) - int(HexEnTray::AutoCapture);
    };
    live.get_cooperation = [&] { return live_coop; };
    live.cooperation_active = [&] { return live_coop == 5; };
    live.cycle_cooperation = [&] { live_coop = (live_coop + 1) % 6; };
    live.get_xray = [&] { return live_xray; };
    live.set_xray = [&](int v) { live_xray = std::clamp(v, 0, 2); };
    live.cycle_xray = [&] { live_xray = (live_xray + 1) % 3; };
    live.trigger_snapshot = [&] { ++live_snaps; };
    single=frame_gen=false;
    updates=hexen::Rate::Full;
    t.width=2880;t.height=1800;t.fresh_hz=27;t.fps=58;t.hdr_active=true;
    t.arch_badge="Fixture";
    p.create(GetModuleHandleW(nullptr),presets,{{"b","Preset B"}},std::move(live),false);
    if(argc==3 && std::wstring(argv[2])==L"--grab") PanelProbe::grab(p);
    if(argc==2) PanelProbe::logical_size(p);
    render("Dashboard");
    if(argc==2) {
        PanelProbe::render_with_ticker(p, std::filesystem::path(argv[1]) / "DashboardTicker.png", 0, false);
        PanelProbe::render_with_ticker(p, std::filesystem::path(argv[1]) / "DashboardTickerTip.png", 1, false);
        PanelProbe::render_with_ticker(p, std::filesystem::path(argv[1]) / "DashboardTickerHover.png", 2, true);
    }
    click("Motion"); render("WarpMotion");
    assert(p.find_button("Direct Drive", tile));
    click("Direct Drive"); assert(!live_direct_drive);
    click("Direct Drive"); assert(live_direct_drive);
    click("Framewarp   ·   Auto"); render("WarpOff"); assert(!warp_on);
    click("Framewarp   ·   Off"); assert(warp_on);
    warp_available=false; render("WarpUnsupported");
    assert(!p.find_button("Framewarp   ·   Auto",tile));
    warp_available=true;
    click("Open lens"); render("LensHeader"); assert(!enabled);
    click("Fold lens"); render("LensClosed"); assert(PanelProbe::folds(p)&1);
    click("Open lens"); render("LensReopen");
    click("System"); render("LensSystem");
    click("Lens"); render("LensLarge"); assert(!(PanelProbe::folds(p)&1));
    click("Fold lens"); render("LargeClosed"); assert(PanelProbe::folds(p)&1);
    click("Compact"); render("WarpCompact");
    click("Framewarp Auto"); render("CompactOff"); assert(!warp_on);
    click("Framewarp Off"); assert(warp_on);
    click("Open lens"); render("CompactLens");
    click("Fold lens"); render("CompactClosed"); assert(PanelProbe::folds(p)&1);
    enabled=true;
    click("Open pipeline"); render("ReturnPipeline");
    click("Pipeline"); render("BackToPipeline");
    click("Half+");render("Pipeline");
    assert(updates==hexen::Rate::AdaptiveHalf);
    click("More stages");render("Details");
    click("Pass 2");render("Grids");
    click("Faster updates");assert(selected_grid==2);render("FastGrid");
    click("More detail");assert(selected_grid==6);render("DetailGrid");
    click("Diagnostics");render("PowerReadings");
    click("Mode");render("Picker");click("Sync   ·   Finished frame");
    assert(single);render("SyncPath");
    click("Motion");render("Motion");
    click("Frame generation");render("Midpoint");
    assert(frame_gen && updates==hexen::Rate::AdaptiveHalf);
    click("System");render("Renderer");click("DX12");
    assert(route==hexen::Output::Dx12);
    need_lock=true; render("RendererNeedLock");
    assert(p.find_button("Lock game window",tile));
    click("Lock game window");
    assert(lock_clicks==1 && !need_lock);
    render("RendererLocked");
    assert(!p.find_button("Lock game window",tile));
    need_lock=true; click("Compatible"); render("RendererCompatNoLock");
    assert(!p.find_button("Lock game window",tile));
    need_lock=false; click("DX12");
    // Exercise every native Modern Dashboard sub-view (zero legacy Classic fallback!)
    click("Image");
    render("DashImageTuning");
    assert(p.find_button("Cinematic", tile));
    click("Cinematic");
    assert(live_tone == 80 && live_struct == 50 && live_img.lighting == 108 && live_img.highlights == 25);
    click("Store A");
    render("DashImageCinematic");
    click("Standard");
    assert(live_tone == 100 && live_struct == 100);
    click("Swap A / B");
    assert(live_tone == 80 && live_struct == 50);
    click("HDR & Guards");
    render("DashImageHdrGuards");
    assert(p.find_button("Paper white", tile) && p.find_button("HUD Guard", tile));
    click("HUD Guard"); assert(!live_hud);
    click("HUD Guard"); assert(live_hud);
    click("Pass 2");
    render("DashQualityGrids");
    click("50%"); assert(live_hist_mix == 50);
    click("Foveation");
    render("DashQualityFoveation");
    click("Foveated NR"); assert(live_focus.enabled);
    click("1x 384"); assert(live_focus.single == foveated::Single::Grid384);
    click("1x 640+"); assert(live_focus.single == foveated::Single::Super640);
    click("1x 384"); assert(live_focus.single == foveated::Single::Grid384);
    click("Reset center and views");
    assert(live_focus.single == foveated::Single::Grid384 && live_focus.enabled);
    // r39 Track 3: Async 1x foveation (Step / 640+) also works cleanly from Dashboard Foveation Studio
    single = false; selected_grid = 2; t.foveated_preset = 1; t.protected_center = "60% x 60%";
    render("DashQualityFoveationAsync1x");
    click("1x Step"); assert(live_focus.single == foveated::Single::Step);
    click("1x 640+"); assert(live_focus.single == foveated::Single::Super640);
    click("1x Step"); assert(live_focus.single == foveated::Single::Step);
    single = true; selected_grid = 6; t.foveated_preset = -1; t.protected_center.clear();
    click("System");
    render("DashSystemBackend");
    click("Capture & Timing");
    render("DashSystemCapture");
    click("Adaptive"); assert(t.wgc_policy == 3);
    click("Diagnostics");
    render("DashDiagOverview");
    click("Inspection");
    render("DashDiagInspection");
    click("X-Ray Heatmap"); assert(live_xray == 2);
    click("X-Ray Delta"); assert(live_xray == 1);
    click("X-Ray Off"); assert(live_xray == 0);
    click("Capture matched PNG trio"); assert(live_snaps == 1);
    // Ensure we stayed in Modern Dashboard across every single sub-view!
    assert(p.panel_width() > 500);
    click("Compact");render("Small");
    if(argc==2) PanelProbe::render_with_ticker(p, std::filesystem::path(argv[1]) / "CompactTicker.png", 0, false);
    click("Diagnostics");render("FromCompact");
    click("Compact");render("SmallAgain");
    click("Mini");render("Pill");click("Expand");render("Expanded");
    p.destroy();
    PanelHooks standalone;
    standalone.standalone=true;
    standalone.folded_strips=3;
    standalone.get_telemetry=[&]{return t;};
    bool returned=false;
    bool fg_warp=false;
    standalone.switch_player=[&]{returned=true;};
    standalone.can_framewarp=[&]{return true;};
    standalone.framewarp=[&]{return fg_warp;};
    standalone.toggle_framewarp=[&]{fg_warp=!fg_warp;};
    p.create(GetModuleHandleW(nullptr),{},{},std::move(standalone),false);
    t.header_title="Native matcher";t.capture_detail="160 real   110 generated";
    render("Frames");
    click("Interpolate");
    assert(fg_warp);
    t.header_title="DX12 CameraField";t.capture_detail="160 real   140 warped";
    render("FramesWarp");
    click("Framewarp · GPU");
    assert(!fg_warp);
    click("Return to enhancement");
    assert(returned && !p.find_button("Model",tile));
    p.destroy();
    // Regression checks for top-left EmblemArt (Effect-ON green-only glow vs Effect-OFF unlit crystal),
    // under-gem refraction, single-Loupe nested bezel retraction, and HexEnTray green/grey corner dot icons.
    if (EmblemArt::master().ready) {
        ScreenSpecularEnv::Snapshot env{};
        constexpr int W = 96, H = 96, pad = 16;
        std::vector<uint32_t> img_cyan(size_t(W) * H, 0), img_gold(size_t(W) * H, 0), img_retract(size_t(W) * H, 0);
        std::vector<uint32_t> up_cyan(64 * 64, 0xff00e8ffu), up_gold(64 * 64, 0xffffc018u);
        EmblemArt::UnderPatch patch_c{up_cyan.data(), 64, 64};
        EmblemArt::UnderPatch patch_g{up_gold.data(), 64, 64};
        EmblemArt::render(img_cyan.data(), W, H, env, 0.25f, pad, EmblemArt::ScreenPos::fallback(),
                          EmblemArt::SweepState{-0.22f, 0.08f, 0.2f, 0.0f, false}, &patch_c);
        EmblemArt::render(img_gold.data(), W, H, env, 0.25f, pad, EmblemArt::ScreenPos::fallback(),
                          EmblemArt::SweepState{-0.22f, 0.08f, 0.2f, 0.0f, false}, &patch_g);
        EmblemArt::render(img_retract.data(), W, H, env, 0.25f, pad, EmblemArt::ScreenPos::fallback(),
                          EmblemArt::SweepState{-0.22f, 0.08f, 0.2f, 1.0f, false}, &patch_c);
        int off_halo_px = 0, refr_diff = 0, retract_diff = 0;
        uint64_t off_green_excess = 0;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const uint32_t c0 = img_cyan[size_t(y) * W + x];
                const int b = c0 & 255, g = (c0 >> 8) & 255, r = (c0 >> 16) & 255, a = (c0 >> 24) & 255;
                if ((x < pad || x >= W - pad || y < pad || y >= H - pad) && a > 2) ++off_halo_px;
                if (g > std::max(r, b)) off_green_excess += uint64_t(g - std::max(r, b));
                if (c0 != img_gold[size_t(y) * W + x]) ++refr_diff;
                if (c0 != img_retract[size_t(y) * W + x]) ++retract_diff;
            }
        }
        // Effect OFF: zero outer glow (neither green nor red), while live refraction & Loupe retract stay intact!
        assert(off_halo_px == 0 && refr_diff > 40 && retract_diff > 40);

        // Effect ON (sw.dormant == true, 0% CPU timer): ONLY the green parts glow conspicuously!
        std::vector<uint32_t> img_on(size_t(W) * H, 0);
        EmblemArt::render(img_on.data(), W, H, env, 0.25f, pad, EmblemArt::ScreenPos::fallback(),
                          EmblemArt::SweepState{-0.22f, 0.08f, 0.0f, 0.0f, true}, nullptr);
        int on_green_halo_px = 0, on_red_halo_px = 0;
        uint64_t on_green_excess = 0;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const uint32_t c = img_on[size_t(y) * W + x];
                const int b = c & 255, g = (c >> 8) & 255, r = (c >> 16) & 255, a = (c >> 24) & 255;
                const bool in_gutter = (x < pad || x >= W - pad || y < pad || y >= H - pad);
                if (in_gutter && a > 4) {
                    if (g > r + 4 && g > b) ++on_green_halo_px;
                    if (r > g + 4) ++on_red_halo_px;
                }
                if (g > std::max(r, b)) on_green_excess += uint64_t(g - std::max(r, b));
            }
        }
        assert(on_green_halo_px > 40 && on_red_halo_px == 0);
        assert(on_green_excess > off_green_excess * 4 + 5000);

        // System tray ON vs OFF icon synthesis (both 32x32 HiDPI and 16x16 standard DPI):
        //   - ON: conspicuous glowing green rings + vivid green bottom-right corner dot
        //   - OFF: unlit rings (no glow) + matte neutral grey bottom-right corner dot
        std::vector<uint32_t> tray_src;
        assert(HexEnTray::load_icon_256(GetModuleHandleW(nullptr), tray_src));
        for (int dim : {32, 16}) {
            std::vector<uint32_t> on_bgra, off_bgra;
            HexEnTray::render_tray_icon_bgra(tray_src.data(), dim, dim, true, on_bgra);
            HexEnTray::render_tray_icon_bgra(tray_src.data(), dim, dim, false, off_bgra);
            assert(int(on_bgra.size()) == dim * dim && int(off_bgra.size()) == dim * dim);
            // Verify HICON roundtrip succeeds for both states
            HICON hi_on = HexEnTray::create_icon_from_bgra(on_bgra.data(), dim, dim);
            HICON hi_off = HexEnTray::create_icon_from_bgra(off_bgra.data(), dim, dim);
            assert(hi_on != nullptr && hi_off != nullptr);
            DestroyIcon(hi_on);
            DestroyIcon(hi_off);
            // Measure overall green dominance (excluding bottom-right dot quadrant) and corner dot color
            uint64_t on_ring_g = 0, off_ring_g = 0;
            int on_dot_green_px = 0, off_dot_grey_px = 0, off_dot_green_px = 0;
            const int q = (dim * 5) / 8;
            for (int y = 0; y < dim; ++y) {
                for (int x = 0; x < dim; ++x) {
                    const uint32_t con = on_bgra[size_t(y) * dim + x];
                    const uint32_t coff = off_bgra[size_t(y) * dim + x];
                    auto unpack = [](uint32_t c, int& r, int& g, int& b, int& a) {
                        b = c & 255; g = (c >> 8) & 255; r = (c >> 16) & 255; a = (c >> 24) & 255;
                    };
                    int r1, g1, b1, a1, r0, g0, b0, a0;
                    unpack(con, r1, g1, b1, a1);
                    unpack(coff, r0, g0, b0, a0);
                    if (x >= q && y >= q) {
                        if (a1 > 200 && g1 > 180 && g1 - std::max(r1, b1) > 60) ++on_dot_green_px;
                        if (a0 > 200 && g0 > 90 && std::abs(r0 - g0) <= 12 && std::abs(b0 - g0) <= 16) ++off_dot_grey_px;
                        if (a0 > 200 && g0 - std::max(r0, b0) > 20) ++off_dot_green_px;
                    } else {
                        if (a1 > 16 && g1 > std::max(r1, b1)) on_ring_g += uint64_t(g1 - std::max(r1, b1)) * uint64_t(a1) / 255u;
                        if (a0 > 16 && g0 > std::max(r0, b0)) off_ring_g += uint64_t(g0 - std::max(r0, b0)) * uint64_t(a0) / 255u;
                    }
                }
            }
            assert(on_dot_green_px >= (dim >= 32 ? 24 : 5));
            assert(off_dot_grey_px >= (dim >= 32 ? 24 : 5) && off_dot_green_px == 0);
            assert(on_ring_g > off_ring_g * 5 + uint64_t(dim * 12));
        }
    }
    // Procedural Loupe bevel, Q6 optics, dormant mode, step_anim bounds, and Flame/Smoke VFX checks
    // (100% self-contained: passes even when executed from an empty temp directory in CI!)
    {
        ScreenSpecularEnv::Snapshot env{};

        LensArt lart;
        const auto sz = LensShape::fit(396, 1.0f, 2880, 1200);
        auto mk_sample = [&](uint8_t b, uint8_t g, uint8_t r, uint64_t seq) {
            LensFeed::Sample s{};
            s.area = {0, 0, sz.cx, sz.cy};
            s.pitch = sz.cx;
            s.origin = 0;
            s.sequence = seq;
            auto buf = std::make_shared<std::vector<uint8_t>>(size_t(sz.cx) * size_t(sz.cy) * 4u);
            for (size_t i = 0; i < size_t(sz.cx) * size_t(sz.cy); ++i) {
                (*buf)[i * 4 + 0] = b; (*buf)[i * 4 + 1] = g; (*buf)[i * 4 + 2] = r; (*buf)[i * 4 + 3] = 255;
            }
            s.pixels = buf;
            return s;
        };
        const auto s_cyan = mk_sample(255, 232, 0, 1);
        const auto s_mag  = mk_sample(160, 16, 255, 2);
        std::vector<uint32_t> b_cyan(size_t(sz.cx) * sz.cy, 0), b_mag(size_t(sz.cx) * sz.cy, 0), b_yaw(size_t(sz.cx) * sz.cy, 0);
        lart.draw(b_cyan.data(), sz.cx, sz.cy, &s_cyan, true, true, &env, -2.0f, -0.22f, 0.08f, false);
        lart.draw(b_mag.data(), sz.cx, sz.cy, &s_mag, true, true, &env, -2.0f, -0.22f, 0.08f, false);
        lart.draw(b_yaw.data(), sz.cx, sz.cy, &s_cyan, true, true, &env, -2.0f, 0.85f, -0.25f, false);
        assert(!lart.bevel_gems.empty());
        int bevel_refr_diff = 0, bevel_yaw_diff = 0;
        for (const auto& bg : lart.bevel_gems) {
            const size_t idx = size_t(bg.y) * size_t(sz.cx) + size_t(bg.x);
            if (b_cyan[idx] != b_mag[idx]) ++bevel_refr_diff;
            if (b_cyan[idx] != b_yaw[idx]) ++bevel_yaw_diff;
        }
        assert(bevel_refr_diff > int(lart.bevel_gems.size() / 2));
        assert(bevel_yaw_diff > int(lart.bevel_gems.size() / 4));

        // Verify smooth flat emerald-cut bezel (zero repeating triangles along the top straight edge)
        // and verify !fresh optical reuse matches fresh draw bit-for-bit!
        {
            int top_tier1_cnt = 0;
            for (const auto& bg : lart.bevel_gems) {
                assert(bg.facet_id < LensArt::kBevelFacets);
                if (bg.y < sz.cy / 4 && bg.x > (sz.cx * 4) / 10 && bg.x < (sz.cx * 6) / 10 && bg.depth_t >= 70 && bg.depth_t <= 185) {
                    assert(bg.facet_id == 1); // edge 0 (top), tier 1 (single unbroken flat main slab)
                    ++top_tier1_cnt;
                }
            }
            assert(top_tier1_cnt > 100);
            std::vector<uint32_t> b_reuse(size_t(sz.cx) * sz.cy, 0);
            lart.draw(b_reuse.data(), sz.cx, sz.cy, &s_cyan, true, true, &env, -2.0f, -0.22f, 0.08f, false);
            lart.draw(b_reuse.data(), sz.cx, sz.cy, &s_cyan, false, true, &env, -2.0f, -0.22f, 0.08f, false);
            assert(b_reuse == b_cyan);
        }

        // Dormant (Effect-ON) Loupe: zero bevel gem shader (identical across yaw angles) and dimmed glow!
        std::vector<uint32_t> b_d0(size_t(sz.cx) * sz.cy, 0), b_d1(size_t(sz.cx) * sz.cy, 0);
        lart.draw(b_d0.data(), sz.cx, sz.cy, &s_cyan, true, true, &env, -2.0f, -0.22f, 0.08f, true);
        lart.draw(b_d1.data(), sz.cx, sz.cy, &s_cyan, true, true, &env, -2.0f, 0.85f, -0.25f, true);
        assert(b_d0 == b_d1);

        // Regression test for PanelStrip::step_anim() bilinear OOB crash (0xC0000005)!
        PanelProbe::test_step_anim_bounds();

        // Regression test for 1.5x default Loupe unfold fire/sparks shader and fold smoke shader!
        {
            const auto sz15 = LensShape::fit(396, PanelStrip::kDefaultScale, 2880, 1200);
            assert(sz15.cx > 900 && sz15.cy > 450);
            std::vector<uint32_t> base_img(size_t(sz15.cx) * sz15.cy, 0);
            LensArt lart15;
            lart15.draw(base_img.data(), sz15.cx, sz15.cy, nullptr, true, true, &env, -2.0f, -0.22f, 0.08f, false);
            auto fire_img = base_img;
            LensVfx::apply_unfold(fire_img.data(), sz15.cx, sz15.cy, 0.22f, 7u);
            int fire_halo_px = 0;
            for (size_t i = 0; i < fire_img.size(); ++i) {
                if (fire_img[i] != base_img[i]) {
                    const uint32_t r = (fire_img[i] >> 16) & 255u;
                    const uint32_t b = fire_img[i] & 255u;
                    if (r > b + 40u) ++fire_halo_px;
                }
            }
            // Center aperture pixel must stay completely untouched by outer fire halo
            assert(fire_img[size_t(sz15.cy / 2) * sz15.cx + sz15.cx / 2] == base_img[size_t(sz15.cy / 2) * sz15.cx + sz15.cx / 2]);
            assert(fire_halo_px > 5000);

            const int sw_sm = sz15.cx + 56, sh_sm = sz15.cy + 92;
            std::vector<uint32_t> smoke_mid(size_t(sw_sm) * sh_sm, 0), smoke_done(size_t(sw_sm) * sh_sm, 0);
            LensVfx::apply_fold_smoke(smoke_mid.data(), sw_sm, sh_sm, sw_sm / 2, 76 + sz15.cy / 2, LensShape::radiusFor(sz15.cx), 0.24f, 7u);
            LensVfx::apply_fold_smoke(smoke_done.data(), sw_sm, sh_sm, sw_sm / 2, 76 + sz15.cy / 2, LensShape::radiusFor(sz15.cx), LensVfx::kFoldTotalDurSec + 0.05f, 7u);
            int smoke_px = 0, done_px = 0;
            for (uint32_t p : smoke_mid) if ((p >> 24) > 12u) ++smoke_px;
            for (uint32_t p : smoke_done) if ((p >> 24) > 0u) ++done_px;
            assert(smoke_px > 5000 && done_px == 0);
        }
    }
    CoUninitialize();
}
