#pragma once

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include "overlay_post_view.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <functional>
#include <utility>
#include <string>
#include <vector>

namespace unified_panel {

// The glass and flame margins have half-turn symmetry. Align the midpoint
// of the whole aperture with the panel, independent of the sheared facets.
// Sizes change coverage in desktop pixels, never the image scale.
struct LensShape {
    using Hex=overlay_extras::SpeedHex;
    static constexpr int margin=48, lip=34;
    static constexpr int radiusFor(int width) { return std::max(1,width/2-margin); }
    static SIZE fit(int panel,int scale,int maxWidth,int maxHeight) {
        // Use up to 24 px of decorative padding before shrinking the glass.
        const int r=std::min({(panel*scale*18+12)/25,maxWidth/2-margin,
                              ((maxHeight/2-10)*36+17)/17});
        if(r<40) return {};
        return {2*(r+margin),2*std::min(maxHeight/2,Hex::height(r)+std::clamp(r/10,lip,84))};
    }
    static Hex::Span face(int cx,int dy,int r) {
        auto span=Hex::row(cx,dy,r);
        // Full and Compact are both multiples of four. Round the flat facet
        // independently of the two slants to keep the exact requested width.
        if(std::abs(dy)==Hex::height(r)) {
            const int width=4*((r*25+36)/72);
            if(dy>0) span.right=span.left+width-1;
            else span.left=span.right-width+1;
        }
        return span;
    }
    static constexpr int anchor(int width) { return width/2; }
    static bool intersects(RECT window,RECT capture) {
        RECT hit{};
        if(!IntersectRect(&hit,&window,&capture)) return false;
        int cx=(window.right-window.left)/2, cy=(window.bottom-window.top)/2;
        int r=radiusFor(window.right-window.left);
        if(hit.left<=window.left+cx && hit.right>window.left+cx &&
           hit.top<=window.top+cy && hit.bottom>window.top+cy) return true;
        for(int y=hit.top-window.top;y<hit.bottom-window.top;++y) {
            const auto span=face(cx,y-cy,r);
            if(span.left<=span.right && window.left+span.left<hit.right &&
               window.left+span.right>=hit.left) return true;
        }
        return false;
    }
};

// The worker hands off the completed surface by swapping buffers. The UI
// samples it in desktop coordinates, even when capture has gone idle.
class LensFeed {
public:
    struct Sample {
        std::shared_ptr<const std::vector<uint8_t>> pixels;
        size_t origin=0;
        int pitch=0;
        const uint8_t* row(int x,int y) const {
            return pixels->data()+4*(origin+size_t(y-area.top)*pitch+x-area.left);
        }
        RECT area{};
        uint64_t sequence=0;
        int passes=0;
        float boost=0;
        uint32_t at(int x,int y) const {
            if(x<area.left || x>=area.right || y<area.top || y>=area.bottom) return 0;
            uint32_t raw;
            std::memcpy(&raw,row(x,y),4);
            return raw|0xff000000;
        }
    };
    static constexpr UINT ready=WM_APP+524;
    std::atomic<bool> wanted{false},available{false};
    std::function<void()> changed; // UI thread only

    void request(RECT screen, HWND listener=nullptr) {
        const bool on=!IsRectEmpty(&screen);
        bool reevaluate=true;
        {
            std::lock_guard<std::mutex> guard(mu);
            if(window!=listener) pending=false;
            window=listener;
            if(EqualRect(&screen,&viewport) && wanted.load()==on) return;
            // Moving within the same target only needs a new crop. Avoid
            // posting a window/capture rescan for every WM_MOVE on a drag.
            if(on && wanted.load() && !IsRectEmpty(&target))
                reevaluate=LensShape::intersects(viewport,target)!=LensShape::intersects(screen,target);
            viewport=screen;
            ++sequence;
            wanted.store(on);
            if(!on) {
                available.store(false);
                source={};
                surface.reset(); spare.reset();
            }
        }
        if(reevaluate && changed) changed();
    }
    bool overlaps(int x,int y,int w,int h) {
        if(!wanted.load()) return false;
        std::lock_guard<std::mutex> guard(mu);
        target={x,y,x+w,y+h};
        return LensShape::intersects(viewport,target);
    }
    void invalidate() {
        std::lock_guard<std::mutex> guard(mu);
        if(!available.exchange(false)) return;
        surface.reset(); spare.reset();
        source={};
        ++sequence;
        notify();
    }
    // Return the previous allocation for the next composition, retaining the
    // two padding rows required by the full-screen swapchain.
    void publish(std::vector<uint8_t>& bgra,int w,int h,int screen_x,int screen_y,int passes,float boost) {
        const size_t bytes=bgra.size();
        if (!wanted.load() || w<1 || h<1 || bytes/4/size_t(w)<size_t(h)) return;
        {
            std::lock_guard<std::mutex> guard(mu);
            if (!wanted.load()) return;
            // A drag or paint may still hold the last completed frame. Reuse
            // its storage only after all UI readers have released it.
            if(surface && surface.use_count()>1) {
                if(spare && spare.use_count()>1) spare.reset();
                surface.swap(spare);
            }
            if(!surface) surface=std::make_shared<std::vector<uint8_t>>();
            surface->swap(bgra);
            frame_passes=passes;
            frame_boost=boost;
            source={screen_x,screen_y,screen_x+w,screen_y+h};
            ++sequence;
            available.store(true);
            notify();
        }
        bgra.resize(bytes);
    }
    bool read(Sample& copy) {
        std::lock_guard<std::mutex> guard(mu);
        pending=false;
        RECT hit{};
        if(!available.load() || !IntersectRect(&hit,&source,&viewport)) {
            copy={};
            return false;
        }
        if(copy.sequence==sequence) return true;
        copy.pitch=source.right-source.left;
        copy.origin=size_t(hit.top-source.top)*copy.pitch+hit.left-source.left;
        copy.pixels=surface;
        OffsetRect(&hit,-viewport.left,-viewport.top);
        copy.area=hit;
        copy.sequence=sequence;
        copy.passes=frame_passes;
        copy.boost=frame_boost;
        return true;
    }
    void clear() { request({}); }
private:
    void notify() {
        if(window && !pending) pending=PostMessageW(window,ready,0,0)!=FALSE;
    }
    std::mutex mu;
    RECT viewport{},source{},target{};
    std::shared_ptr<std::vector<uint8_t>> surface,spare;
    uint64_t sequence=0;
    int frame_passes=0;
    float frame_boost=0;
    HWND window=nullptr;
    bool pending=false;
};

// The bezel uses just the flame plume from the wordmark. The glass and
// specular highlights are independent of the cached flame texture.
struct LensArt : LensShape {
    static constexpr int texture_w=346,texture_h=396;
    std::vector<uint32_t> backing;
    int width=0,height=0;

    static bool load(uint32_t* pixels) {
        // The UI thread can start independently of the capture worker.
        struct Apartment {
            HRESULT hr=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
            ~Apartment() { if(SUCCEEDED(hr)) CoUninitialize(); }
        } apartment;
        using Microsoft::WRL::ComPtr;
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> format;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(factory.GetAddressOf())))) return false;
        auto module=GetModuleHandleW(nullptr);
        auto resource=FindResourceW(module,MAKEINTRESOURCEW(102),MAKEINTRESOURCEW(10));
        if (resource) {
            auto data=static_cast<BYTE*>(LockResource(LoadResource(module,resource)));
            if(!data || FAILED(factory->CreateStream(&stream)) ||
               FAILED(stream->InitializeFromMemory(data,SizeofResource(module,resource))) ||
               FAILED(factory->CreateDecoderFromStream(stream.Get(),nullptr,WICDecodeMetadataCacheOnLoad,&decoder)))
                return false;
        }
#ifdef HEXEN_PANEL_TESTS
        else if(FAILED(factory->CreateDecoderFromFilename(L"docs\\images\\hexen_logo_wordmark.png",
                   nullptr,GENERIC_READ,WICDecodeMetadataCacheOnLoad,&decoder))) return false;
#else
        else return false;
#endif
        WICRect crop{968,60,texture_w,texture_h};
        if (FAILED(decoder->GetFrame(0,&frame)) || FAILED(factory->CreateFormatConverter(&format)) ||
            FAILED(format->Initialize(frame.Get(),GUID_WICPixelFormat32bppPBGRA,WICBitmapDitherTypeNone,
                   nullptr,0.,WICBitmapPaletteTypeCustom))) return false;
        return SUCCEEDED(format->CopyPixels(&crop,texture_w*4,texture_w*texture_h*4,reinterpret_cast<BYTE*>(pixels)));
    }
    // Match the flame's inner contour to the sheared rim, turning the same
    // plume through 180 degrees on the opposite side. No logo text or X.
    // Filter premultiplied fire so transparent pixels cannot bleed black
    // or the letters' silver highlights into a stretched flame.
    static uint32_t mix(uint32_t a,uint32_t b,float t) {
        const unsigned weight=unsigned(std::clamp(t,0.f,1.f)*256.f+.5f);
        constexpr uint32_t mask=0x00ff00ff;
        auto pair=[&](int k) {
            return ((((a>>k)&mask)*(256-weight)+((b>>k)&mask)*weight+0x00800080)>>8)&mask;
        };
        return pair(0)|(pair(8)<<8);
    }
    static std::vector<uint32_t> load_flame_texture() {
        std::vector<uint32_t> tex(texture_w*texture_h);
        if(!load(tex.data())) return {};
        for(int i=0;i<texture_w*texture_h;++i) {
            const unsigned c=tex[i];
            const int red=(c>>16)&255,green=(c>>8)&255,blue=c&255;
            const int a=std::clamp(std::min({red-6,red-green+12,red-blue-8})*12,0,255);
            tex[i]=attenuate((std::min(255u,unsigned(red*2))<<24)|(c&0xffffff),a);
        }
        return tex;
    }
    void flames(int sw,int sh,const uint32_t* tex) {
        const int cx=sw/2,cy=sh/2,r=radiusFor(sw)+3;
        const float hh=float(Hex::height(r));
        if(cx<=r || cy<=hh) return;
        auto sample=[&](float u,float v) {
            u=std::clamp(u-968,0.f,float(texture_w-2));
            v=std::clamp(v-60,0.f,float(texture_h-2));
            const uint32_t* p=tex+int(v)*texture_w+int(u);
            return mix(mix(p[0],p[1],u-int(u)),mix(p[texture_w],p[texture_w+1],u-int(u)),v-int(v));
        };
        for(int y=0;y<sh;++y) for(int sign:{-1,1}) {
            const float dy=float(sign*(y-cy)),t=std::clamp(dy/hh,-1.f,1.f);
            const float side=r*(1.f-std::max((1.f/3+t)/3,(-t-1.f/3)/4));
            const float sy=std::abs(dy)<=hh ? 267+120*t :
                dy<0 ? 147-82*(-dy-hh)/(cy-hh) : 387+68*(dy-hh)/(cy-hh);
            const float edge=sy<=225 ? 1186+std::max(0.f,sy-147)*42/78 :
                                       1228-std::min(162.f,sy-225)*111/162;
            const float stretch=(1306-edge)/(cx-side);
            const int from=std::abs(dy)<=hh ? std::max(1,int(side)-3) : 1;
            for(int dx=from;dx<cx;++dx) {
                const int x=cx+sign*dx;
                const float sx=dx<side ? 968+dx*(edge+4-968)/side : edge+4+(dx-side)*stretch;
                auto color=sample(sx,sy);
                if(stretch>1.5f && dx>=side)
                    color=mix(sample(sx-stretch*.25f,sy),sample(sx+stretch*.25f,sy),.5f);
                const int fade=std::min({x,sw-1-x,y,sh-1-y,10});
                backing[y*sw+x]=attenuate(color,unsigned(255*fade*std::min(1.f,4.f*dx/sw)/10));
            }
        }
    }
    void prepare(int sw,int sh) {
        if(width==sw && height==sh) return;
        width=sw; height=sh;
        backing.assign(sw*sh,0);
        // WIC decoding and premultiplication are independent of pane size.
        static const auto plume=load_flame_texture();
        artwork=!plume.empty();
        if(artwork) flames(sw,sh,plume.data());
        finish(sw,sh);
    }
    bool artwork=false;
    // The window is exactly the size of the rendered strip, including in
    // Compact. The glass itself never transforms the underlying pixels.
    // Exact comparison, outside the capture mutex. Start at the middle
    // to exit quickly for motion. Ignore changes hidden behind the chrome.
    bool unchanged(const LensFeed::Sample& a,const LensFeed::Sample& b) const {
        if(!width || !height || !a.pixels || !b.pixels || !EqualRect(&a.area,&b.area)) return false;
        const int r=radiusFor(width);
        const int rows=a.area.bottom-a.area.top;
        for(int i=0;i<rows;++i) {
            const int y=a.area.top+(rows/2+i)%rows;
            auto s=face(width/2,y-height/2,r);
            const int x=std::max(s.left,int(a.area.left));
            const int end=std::min(s.right+1,int(a.area.right));
            if(x<end && std::memcmp(a.row(x,y),b.row(x,y),size_t(end-x)*4)) return false;
        }
        return true;
    }
    struct Band { int y,begin,end; };
    std::vector<Band> bands;
    // The center only needs a direct opaque copy. Blend the cached glass
    // in horizontal runs, with identical /255 rounding on vector and tail.
    static void blend(uint32_t* dst,const uint32_t* ink,const uint8_t* raw,int n) {
#if defined(__ARM_NEON) || defined(__aarch64__)
        for(;n>=8;n-=8,dst+=8,ink+=8,raw+=32) {
            auto src=vld4_u8(reinterpret_cast<const uint8_t*>(ink));
            auto bg=vld4_u8(raw);
            bg.val[3]=vdup_n_u8(255);
            const auto inv=vmvn_u8(src.val[3]);
            for(int c=0;c<3;++c) {
                auto v=vmlal_u8(vdupq_n_u16(128),bg.val[c],inv);
                bg.val[c]=vadd_u8(src.val[c],vshrn_n_u16(vsraq_n_u16(v,v,8),8));
            }
            vst4_u8(reinterpret_cast<uint8_t*>(dst),bg);
        }
#endif
        while(n-->0) {
            uint32_t pixel;
            std::memcpy(&pixel,raw,4);
            *dst++=over(*ink++,pixel|0xff000000u);
            raw+=4;
        }
    }
    void draw(uint32_t* out,int sw,int sh,const LensFeed::Sample* live,bool fresh=true) {
        if(sw<80 || sh<40) { std::fill_n(out,sw*sh,0); return; }
        prepare(sw,sh);
        if(fresh || !live) std::copy(backing.begin(),backing.end(),out);
        if(!live) return;
        auto band=bands.begin();
        const int cx=sw/2,cy=sh/2,radius=radiusFor(sw);
        for(int y=0;y<sh;++y) {
            const auto span=face(cx,y-cy,radius);
            if(span.right<span.left) continue;
            uint32_t* line=out+y*sw;
            const uint32_t* ink=backing.data()+y*sw;
            const int left=span.left,right=span.right+1;
            int start=std::clamp(int(live->area.left),left,right);
            int end=std::clamp(int(live->area.right),start,right);
            if(y<live->area.top || y>=live->area.bottom) start=end=left;
            if(!fresh) {
                std::copy(ink+left,ink+start,line+left);
                std::copy(ink+end,ink+right,line+end);
            }
            // Stream from the immutable frame into the DIB once. Each
            // tinted run blends directly, without reading the output back.
            auto clear_glass=[&](int first,int limit) {
                if(first>=limit) return;
                const auto* src=live->row(first,y);
                for(int x=first;x<limit;++x) {
                    uint32_t raw;
                    std::memcpy(&raw,src+(x-first)*4,4);
                    line[x]=raw|0xff000000;
                }
            };
            for(;band!=bands.end() && band->y==y;++band) {
                const int first=std::max(start,band->begin);
                const int limit=std::min(end,band->end);
                if(first>=limit) continue;
                clear_glass(start,first);
                blend(line+first,ink+first,live->row(first,y),limit-first);
                start=limit;
            }
            clear_glass(start,end);
        }
    }
    static uint32_t attenuate(uint32_t pixel,unsigned factor) {
        // Scale two independent 8-bit lanes at once with rounded /255.
        constexpr uint32_t mask=0x00ff00ffu;
        auto pair=[&](uint32_t v) {
            uint32_t t=(v&mask)*factor+0x00800080u;
            return ((t+((t>>8)&mask))>>8)&mask;
        };
        return pair(pixel)|(pair(pixel>>8)<<8);
    }
    static uint32_t over(uint32_t tint,uint32_t scene) {
        return tint+attenuate(scene,255-(tint>>24));
    }
    // Signed distances in physical pixels keep the parallel rails the same
    // optical width on all six faces. Smooth one-pixel coverage at each cut.
    static float coverage(float d) {
        const float t=std::clamp(.5f+d*.8f,0.f,1.f);
        return t*t*(3-2*t);
    }
    // A single continuous bevel. Blend the distances to adjacent sides
    // at a vertex, so reflections turn the corner without a radial seam.
    static float smooth_min(float a,float b,float radius) {
        const float v=std::max(0.f,radius-std::abs(a-b));
        return std::min(a,b)-.25f*v*v/radius;
    }
    static float falloff(float x) {
        const float t=std::max(0.f,1.f-x*x);
        return t*t;
    }
    static uint32_t facet(int dx,int dy,int r,int h,uint32_t fire) {
        const float width=std::clamp(r*.074f,7.f,35.f);
        const float kink=float(h/3);
        const float longSlope=float(r)/(3*h),shortSlope=float(r)/(4*h);
        const float d[6]={float(h+dy),float(h-dy),
            (r+dx-(kink-dy)*longSlope)*.817f,(r-dx-(kink+dy)*longSlope)*.817f,
            (r+dx-(dy-kink)*shortSlope)*.884f,(r-dx-(-dy-kink)*shortSlope)*.884f};
        const float rim=3.3f+.003f*r;
        float nearest=d[0],next=1.e6f;
        for(int i=1;i<6;++i) {
            next=std::min(next,std::max(nearest,d[i]));
            nearest=std::min(nearest,d[i]);
        }
        if(nearest < -rim-1.0f) return fire;
        if(nearest > width+5) return 0;
        const float bend=std::clamp((nearest+rim)/(width+rim),0.f,1.f);
        const float depth=smooth_min(nearest,next,3.f+.5f*width*bend);
        const float x=float(dx)/r,y=float(dy)/h;
        // Sky, reflected fire and two softbox highlights are evaluated in
        // pane coordinates, never selected by which side happened to win.
        const float sky=std::clamp(.45f-.59f*y+.12f*x,0.f,1.f);
        const float focus=falloff((x+.26f*y+.12f)*1.94f);
        const float beam=falloff((x+.42f*y+.69f)*4.3f)+falloff((x+.3f*y-.68f)*5.f);
        const uint32_t hue=mix(0xffff8036,0xff56ceff,sky);
        const uint32_t white=mix(0xffffe4ba,0xffe4fbff,sky);
        const uint32_t ink=mix(0xff48172a,0xff0c254d,sky);
        const float flash=std::min(1.f,focus+.68f*beam);
        const float t=std::clamp((depth+rim)/(width+rim),0.f,1.f);
        // Fresnel lift on the rolled outer edge, a deep internal reflection,
        // and a faint caustic that fades to clear glass toward the center.
        const float glare=falloff((depth+rim*.45f)/(1.7f+rim*.21f));
        uint32_t lip=mix(ink,hue,.27f+.36f*flash);
        lip=mix(lip,white,glare*(.70f+.30f*flash));
        const float hairline=coverage(.52f-std::abs(depth+rim*.61f));
        lip=mix(lip,0xffffffff,hairline*(.28f+.66f*flash));
        lip=mix(fire,lip,coverage(depth+rim));
        if(depth<-.5f) return lip;
        const float edge=falloff((t-.22f)*4.3f);
        const float returnLight=falloff((t-.69f)*4.1f);
        uint32_t pane=attenuate(ink,unsigned(142*falloff((t-.45f)*2.65f)));
        pane=over(attenuate(hue,unsigned((43+94*flash)*returnLight)),pane);
        pane=over(attenuate(white,unsigned((52+66*sky+63*beam)*edge)),pane);
        const float crest=falloff((depth-width*.54f)/(1.1f+width*.019f));
        pane=over(attenuate(white,unsigned(crest*(45+140*flash))),pane);
        return mix(lip,pane,coverage(depth-.6f));
    }
    void finish(int sw,int sh) {
        bands.clear();
        const int cx=sw/2,cy=sh/2,r=radiusFor(sw),hh=Hex::height(r);
        for(int y=0;y<sh;++y) {
            const int dy=y-cy;
            const auto span=face(cx,dy,r);
            // Only the silhouette and the two corner glints can reach the
            // flame margin. Leave the rest of the texture untouched.
            const auto outer=Hex::row(cx,dy,r+56);
            int begin=-1;
            for(int x=std::max(0,outer.left);x<=std::min(sw-1,outer.right);++x) {
                auto& px=backing[y*sw+x];
                const int dx=x-cx;
                const bool inside=span.contains(x);
                const int edge=std::min({x-span.left,span.right-x,hh-std::abs(dy)});
                if(!inside || edge<52) px=facet(dx,dy,r,hh,inside?0:px);
                else px=0;
                float light=0;
                if(inside && dy<-hh/5) {
                    // Curved, feathered reflections across the upper glass.
                    const float v=-float(dy)/hh;
                    const float u=float(dx)/r-.48f*v+.16f*v*v;
                    const float fade=(v-.20f)*1.25f;
                    light=fade*(50*falloff((u+.66f)/.16f)+35*falloff((u+.46f)/.019f)
                         +13*falloff((u-.18f)/.4f)+11*falloff((u+.03f)/.055f));
                }
                if(std::abs(std::abs(dy)-hh)<24) {
                    const int s=dy<0?1:-1;
                    const float a=std::abs(dx-s*(r+5)*5.f/6);
                    const float b=std::abs(dy+s*(hh+2.f));
                    light=std::min(255.f,std::max({light,260-6*a-108*b,
                        224-112*a-20*b,268-7*(a*a+b*b)}));
                }
                if(light>0) px=over(attenuate(0xffffffff,unsigned(light)),px);
                const bool tinted=inside && px!=0;
                if(tinted && begin<0) begin=x;
                if(!tinted && begin>=0) {
                    bands.push_back({y,begin,x});
                    begin=-1;
                }
            }
        }
    }
};

// Two owned, non-activating popups keep the original panel hit areas intact.
// A frame is painted only when the crop changes or the tape advances a pixel.
class PanelStrip {
public:
    static constexpr int tape_h=32;
    static constexpr UINT fold=WM_APP+523, dock_change=WM_APP+525;
    int scale=1,headroom=0,strip_h=tape_h;
    bool docked=true;
    ~PanelStrip() { release_glass(); release_ticker_fonts(); }
    void set_docked(bool attached) {
        if(!attached && docked) GetWindowRect(window,&floating);
        docked=attached;
    }
    HWND window=nullptr;
    void create(HWND parent,bool magnifier,LensFeed* source,HFONT body) {
        owner=parent;
        lens=magnifier;
        feed=source;
        font=body;
        WNDCLASSEXW wc{sizeof(wc)};
        wc.hInstance=GetModuleHandleW(nullptr);
        wc.style=CS_DBLCLKS;
        wc.lpfnWndProc=proc;
        wc.lpszClassName=L"HexEnPanelStrip";
        wc.hCursor=LoadCursorW(nullptr,IDC_HAND);
        RegisterClassExW(&wc);
        window=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_LAYERED|WS_EX_TOPMOST,
            wc.lpszClassName,lens?L"HexEn pixel loupe":L"HexEn live marquee",WS_POPUP,
            0,0,1,1,owner,nullptr,wc.hInstance,this);
        if (window) {
            if(!lens) SetLayeredWindowAttributes(window,0,255,LWA_ALPHA);
            SetWindowDisplayAffinity(window,WDA_EXCLUDEFROMCAPTURE);
        }
    }
    void destroy() {
        show(false);
        if(window) DestroyWindow(window);
        window=nullptr;
        feed=nullptr;
        release_ticker_fonts();
    }
    bool shown() const { return visible; }
    void show(bool on) {
        if(!window || visible==on) return;
        visible=on;
        if(on) {
            place();
            last_time=GetTickCount64();
            if(!lens) SetTimer(window,1,40,nullptr);
            ShowWindow(window,SW_SHOWNOACTIVATE);
            SetWindowDisplayAffinity(window,WDA_EXCLUDEFROMCAPTURE);
            InvalidateRect(window,nullptr,FALSE);
        } else {
            KillTimer(window,1);
            if(GetCapture()==window) ReleaseCapture();
            ShowWindow(window,SW_HIDE);
            if(lens && feed) feed->clear();
            message.clear();
            if(lens) { frame={}; release_glass(); art={}; }
            hovering=has_frame=false;
        }
    }
    static RECT work_area(RECT bounds) {
        MONITORINFO info{sizeof(info)};
        if(GetMonitorInfoW(MonitorFromRect(&bounds,MONITOR_DEFAULTTONEAREST),&info))
            return info.rcWork;
        return {0,0,GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN)};
    }
    // A parked panel can extend into another display below this one.
    // Its title and grip own the dock, even if most of the body is offscreen.
    static RECT panel_area(RECT panel) {
        panel.bottom=std::min(panel.bottom,panel.top+34);
        return work_area(panel);
    }
    RECT destination(RECT panel,bool attached) const {
        const RECT work=attached ? panel_area(panel) : work_area(floating);
        const int pw=panel.right-panel.left;
        const auto size=LensShape::fit(pw,scale,work.right-work.left,
            attached ? headroom : int(work.bottom-work.top));
        LONG x=attached ? panel.left+pw/2-LensShape::anchor(size.cx) :
            (floating.left+floating.right-size.cx)/2;
        LONG y=attached ? panel.top-size.cy : (floating.top+floating.bottom-size.cy)/2;
        x=std::clamp(x,work.left,work.right-size.cx);
        y=std::clamp(y,work.top,work.bottom-size.cy);
        return {x,y,x+size.cx,y+size.cy};
    }
    void place() {
        if(!window || !visible) return;
        RECT r{};
        GetWindowRect(owner,&r);
        if(!lens) {
            const int th=strip_h>0?strip_h:tape_h;
            SetWindowPos(window,nullptr,r.left,r.bottom,r.right-r.left,th,SWP_NOACTIVATE|SWP_NOZORDER);
            return;
        }
        RECT screen=destination(r,docked);
        if(IsRectEmpty(&screen)) return;
        if(!docked) floating=screen;
        if(feed) feed->request(screen,window);
        const auto before=frame.sequence;
        has_frame=feed && feed->read(frame);
        RECT prior{};
        GetWindowRect(window,&prior);
        if(bitmap && EqualRect(&prior,&screen) && frame.sequence==before) return;
        // Position and pixels change in a single DWM transaction.
        POINT point{screen.left,screen.top};
        if(!present_glass(screen.right-screen.left,screen.bottom-screen.top,&point))
            InvalidateRect(window,nullptr,FALSE);
    }
    template<class T> void update(const T& t,bool enabled,bool lens_only=false) {
        if(lens) return;
        char rate[128],power[160];
        if(lens_only)
            std::snprintf(rate,sizeof(rate),"Lens only  ·  NPU %.1f ms  ·  %.0f fresh/s",t.npu_ms,t.fresh_hz);
        else if(enabled)
            std::snprintf(rate,sizeof(rate),"%.0f FPS  ·  NPU %.1f ms  ·  %.0f fresh/s",
                          t.fps,t.npu_ms,t.fresh_hz);
        else std::snprintf(rate,sizeof(rate),"Effect paused  ·  Ctrl+Alt+F8 to resume");
        std::string line;
        auto append=[&](const char* part) {
            if(!line.empty()) line+="  ·  ";
            line+=part;
        };
        auto rail=[&](const char* name,double watts) {
            if(watts<0) return;
            std::snprintf(power,sizeof(power),"%s %.1f W",name,watts);
            append(power);
        };
        rail("NPU",t.npu_watts);
        rail("SoC",t.soc_watts);
        if((enabled || lens_only) && t.npu_watts>=.05 && t.sustained_tops>.05) {
            std::snprintf(power,sizeof(power),"%.2f TOPS/W",t.sustained_tops/t.npu_watts);
            append(power);
        }
        if(line.empty()) line="Power readings unavailable  ·  See Diagnostics for details";
        char path[128];
        std::snprintf(path,sizeof(path),"%d × %d  ·  %s  ·  %.1f%% suppressed",t.width,t.height,
                      t.is_dxgi?"DXGI":"WGC",t.suppressed_pct);
        stats={rate,line,t.width>0&&t.height>0?path:"Waiting for a capture source"};
        if(message.empty()) select_message();
    }
    void paint(HDC target,int w,int h) {
        if(w<=0 || h<=0) return;
        ensure_ticker_fonts(h);
        const bool tip=slot%2;
        const COLORREF panel=RGB(21,23,26), well=hovering?RGB(25,28,31):RGB(16,19,22),
                       wire=RGB(71,83,93), border=RGB(77,87,98), seam=RGB(36,42,47),
                       white=RGB(241,243,246), muted=RGB(195,205,217),
                       lime=RGB(188,246,113), green=RGB(33,45,30), green_edge=RGB(62,92,46),
                       blue=RGB(118,196,255), blue_bg=RGB(24,38,52), blue_edge=RGB(62,102,136);
        const COLORREF accent=tip?blue:lime, badge_bg=tip?blue_bg:green, badge_edge=tip?blue_edge:green_edge;
        auto sc=[&](int v) { return MulDiv(v,h,tape_h); };
        auto old_pen=SelectObject(target,GetStockObject(DC_PEN));
        auto old_brush=SelectObject(target,GetStockObject(DC_BRUSH));
        auto fill=[&](int a,int b,int c,int d,COLORREF ink) {
            RECT r{a,b,c,d};
            SetDCBrushColor(target,ink);
            FillRect(target,&r,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        };
        auto round_box=[&](int a,int b,int c,int d,int radius,COLORREF bg,COLORREF edge) {
            SetDCPenColor(target,edge);
            SetDCBrushColor(target,bg);
            RoundRect(target,a,b,c,d,radius,radius);
        };
        fill(0,0,w,h,wire);
        fill(1,1,w-1,h-1,panel);
        fill(1,0,w-1,1,seam);
        const int pad_x=sc(8), pad_y=sc(4), well_r=sc(8);
        round_box(pad_x,pad_y,w-pad_x,h-pad_y,well_r,well,hovering?border:seam);
        const int badge_l=sc(12), badge_t=sc(6), badge_r=sc(84), badge_b=h-sc(6);
        if(badge_r+sc(20)<w) {
            round_box(badge_l,badge_t,badge_r,badge_b,sc(6),badge_bg,badge_edge);
            const int dot_s=std::max(4,sc(5)), dot_x=sc(19), dot_y=(h-dot_s)/2;
            round_box(dot_x,dot_y,dot_x+dot_s,dot_y+dot_s,dot_s,accent,accent);
        }
        auto prev_font=SelectObject(target,badge_font?badge_font:font);
        SetBkMode(target,TRANSPARENT);
        SetTextColor(target,accent);
        RECT badge_rc{sc(27),badge_t,badge_r-sc(4),badge_b};
        DrawTextW(target,tip?L"TIP":slot%6==2?L"POWER":slot%6==4?L"INPUT":L"LIVE",-1,&badge_rc,
                  DT_NOPREFIX|DT_SINGLELINE|DT_VCENTER|DT_CENTER);
        const std::wstring wmsg=to_wide_strip(message);
        SelectObject(target,body_font?body_font:font);
        SIZE extent{};
        if(!wmsg.empty())
            GetTextExtentPoint32W(target,wmsg.data(),int(wmsg.size()),&extent);
        length=extent.cx;
        const int text_x=sc(94), text_r=w-sc(28);
        if(text_r>text_x && !wmsg.empty()) {
            SetTextColor(target,tip?muted:white);
            RECT clip{text_x,pad_y,text_r,h-pad_y};
            ExtTextOutW(target,text_x-scroll,(h-extent.cy)/2,ETO_CLIPPED,&clip,
                        wmsg.data(),UINT(wmsg.size()),nullptr);
        }
        if(hovering) {
            const int bw=std::max(2,sc(2)), bh=std::max(6,sc(10)), by=(h-bh)/2, bx=w-sc(21);
            fill(bx,by,bx+bw,by+bh,accent);
            fill(bx+bw+std::max(2,sc(2)),by,bx+bw*2+std::max(2,sc(2)),by+bh,accent);
        } else {
            SelectObject(target,icon_font?icon_font:font);
            SetTextColor(target,RGB(140,152,166));
            RECT chev{w-sc(25),pad_y,w-sc(10),h-pad_y};
            DrawTextW(target,L"›",-1,&chev,DT_NOPREFIX|DT_SINGLELINE|DT_VCENTER|DT_CENTER);
        }
        SelectObject(target,prev_font);
        SelectObject(target,old_brush);
        SelectObject(target,old_pen);
    }
#ifdef HEXEN_PANEL_TESTS
    friend struct PanelProbe;
#endif
private:
    HWND owner=nullptr;
    LensFeed* feed=nullptr;
    LensFeed::Sample frame;
    LensArt art;
    HFONT font=nullptr;
    int cached_font_h=0;
    HFONT badge_font=nullptr,body_font=nullptr,icon_font=nullptr;
    bool lens=false,visible=false,has_frame=false,hovering=false,moved=false;
    POINT down{};
    RECT floating{},drag_start{};
    HDC glass_dc=nullptr;
    HBITMAP bitmap=nullptr;
    HGDIOBJ prior_bitmap=nullptr;

    static std::wstring to_wide_strip(const std::string& text) {
        if(text.empty()) return {};
        const int need=MultiByteToWideChar(CP_UTF8,0,text.data(),int(text.size()),nullptr,0);
        if(need<=0) return {};
        std::wstring out(size_t(need),L'\0');
        MultiByteToWideChar(CP_UTF8,0,text.data(),int(text.size()),&out[0],need);
        return out;
    }
    void release_ticker_fonts() {
        if(badge_font) DeleteObject(badge_font);
        if(body_font) DeleteObject(body_font);
        if(icon_font) DeleteObject(icon_font);
        badge_font=body_font=icon_font=nullptr;
        cached_font_h=0;
    }
    void ensure_ticker_fonts(int h) {
        if(h<=0 || (cached_font_h==h && badge_font && body_font && icon_font)) return;
        release_ticker_fonts();
        badge_font=CreateFontW(-std::max(10,MulDiv(11,h,tape_h)),0,0,0,700,0,0,0,
                               DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
        body_font=CreateFontW(-std::max(12,MulDiv(13,h,tape_h)),0,0,0,400,0,0,0,
                              DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
        icon_font=CreateFontW(-std::max(12,MulDiv(14,h,tape_h)),0,0,0,400,0,0,0,
                              DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
        cached_font_h=h;
    }
    uint32_t* glass_pixels=nullptr;
    int slot=0,scroll=0,length=0;
    ULONGLONG elapsed=0,last_time=0;
    std::array<std::string,3> stats;
    std::string message;

    void release_glass() {
        if(prior_bitmap) SelectObject(glass_dc,prior_bitmap);
        if(bitmap) DeleteObject(bitmap);
        if(glass_dc) DeleteDC(glass_dc);
        prior_bitmap=nullptr; bitmap=nullptr; glass_dc=nullptr; glass_pixels=nullptr;
    }
    bool present_glass(int w,int h,POINT* destination=nullptr) {
        if(w<=0 || h<=0) return false;
        const bool fresh=!bitmap || art.width!=w || art.height!=h;
        if(fresh) {
            release_glass();
            glass_dc=CreateCompatibleDC(nullptr);
            if(!glass_dc) return false;
            BITMAPINFO bi{};
            bi.bmiHeader={sizeof(BITMAPINFOHEADER),w,-h,1,32,BI_RGB};
            void* pixels=nullptr;
            bitmap=CreateDIBSection(glass_dc,&bi,DIB_RGB_COLORS,&pixels,nullptr,0);
            if(!bitmap) { release_glass(); return false; }
            glass_pixels=static_cast<uint32_t*>(pixels);
            prior_bitmap=SelectObject(glass_dc,bitmap);
        }
        art.draw(glass_pixels,w,h,has_frame?&frame:nullptr,fresh);
        SIZE size{w,h};
        POINT origin{};
        BLENDFUNCTION blend{AC_SRC_OVER,0,255,AC_SRC_ALPHA};
        return UpdateLayeredWindow(window,nullptr,destination,&size,glass_dc,&origin,0,&blend,ULW_ALPHA)!=FALSE;
    }

    void select_message() {
        static const char* tips[]={
            "Fold the lens from the header or right-click the glass.",
            "Drag the glass to float. Double-click to dock it again.",
            "Hover here to pause. Click to skip to the next message.",
            "Right-click a slider to restore its default.",
            "Use Fovea and Outline P1 to see the protected center.",
            "Ctrl+Alt+N switches between the panel and the mini pill."
        };
        message=slot%2?tips[slot/2]:stats[(slot/2)%3];
        elapsed=0;
        scroll=0;
        length=0;
        if(window) InvalidateRect(window,nullptr,FALSE);
    }
    void advance() { slot=(slot+1)%12; select_message(); }
    void tick(ULONGLONG now) {
        if(lens) {
            const auto prior=frame;
            const bool fresh=feed && feed->read(frame);
            const bool repaint=fresh!=has_frame ||
                (fresh && prior.sequence!=frame.sequence && !art.unchanged(prior,frame));
            has_frame=fresh;
            if(repaint) {
                // WM_PAINT can starve behind capture notifications or drag
                // messages. Commit the newest crop on this UI turn instead.
                InvalidateRect(window,nullptr,FALSE);
                if(visible) UpdateWindow(window);
            }
        } else if(!hovering && GetCapture()!=window) {
            elapsed+=std::min<ULONGLONG>(now-last_time,150);
            int next=elapsed<1700?0:int((elapsed-1700)/21);
            if(next>length+8) advance();
            else if(scroll!=next) { scroll=next; InvalidateRect(window,nullptr,FALSE); }
        }
        last_time=now;
    }
    static LRESULT CALLBACK proc(HWND win,UINT msg,WPARAM wp,LPARAM lp) {
        if(msg==WM_NCCREATE) SetWindowLongPtrW(win,GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        auto* self=reinterpret_cast<PanelStrip*>(GetWindowLongPtrW(win,GWLP_USERDATA));
        if(!self) return DefWindowProcW(win,msg,wp,lp);
        POINT pt{short(LOWORD(lp)),short(HIWORD(lp))};
        switch(msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_ERASEBKGND: return 1;
        case LensFeed::ready:
        case WM_TIMER: if(self->visible) self->tick(GetTickCount64()); return 0;
        case WM_RBUTTONDOWN:
            SendMessageW(self->owner,fold,self->lens?1:2,0);
            return 0;
        case WM_SETCURSOR:
            if(self->lens) { SetCursor(LoadCursorW(nullptr,IDC_SIZEALL)); return TRUE; }
            break;
        case WM_LBUTTONDBLCLK:
            if(self->lens) {
                SendMessageW(self->owner,dock_change,1,0);
                return 0;
            }
            [[fallthrough]];
        case WM_LBUTTONDOWN:
            ClientToScreen(win,&pt);
            GetWindowRect(win,&self->drag_start);
            self->down=pt;
            self->moved=false;
            SetCapture(win);
            return 0;
        case WM_MOUSEMOVE:
            if(!self->hovering) {
                self->hovering=true;
                TRACKMOUSEEVENT t{sizeof(t),TME_LEAVE,win,0};
                TrackMouseEvent(&t);
                if(!self->lens) InvalidateRect(win,nullptr,FALSE);
            }
            if(GetCapture()==win) {
                ClientToScreen(win,&pt);
                if(!self->moved && std::abs(pt.x-self->down.x)<4 && std::abs(pt.y-self->down.y)<4) return 0;
                self->moved=true;
                if(self->lens) {
                    self->docked=false;
                    self->floating=self->drag_start;
                    OffsetRect(&self->floating,pt.x-self->down.x,pt.y-self->down.y);
                    self->place();
                }
            }
            return 0;
        case WM_MOUSELEAVE:
            self->hovering=false;
            if(!self->lens) InvalidateRect(win,nullptr,FALSE);
            return 0;
        case WM_LBUTTONUP:
            if(GetCapture()!=win) return 0;
            ReleaseCapture();
            if(self->lens) {
                if(self->moved) {
                    RECT panel{};
                    GetWindowRect(self->owner,&panel);
                    const RECT dock=self->destination(panel,true);
                    if(std::abs(self->floating.bottom-dock.bottom)<=20 &&
                       std::abs(self->floating.left-dock.left)<=32) self->docked=true;
                    SendMessageW(self->owner,dock_change,0,0);
                }
                return 0;
            }
            if(self->moved) return 0;
            self->advance();
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc=BeginPaint(win,&ps);
            RECT r{};
            GetClientRect(win,&r);
            if(self->lens) {
                self->present_glass(r.right,r.bottom);
                EndPaint(win,&ps);
                return 0;
            }
            HDC mem=CreateCompatibleDC(dc);
            BITMAPINFO bi{};
            bi.bmiHeader={sizeof(BITMAPINFOHEADER),r.right,-r.bottom,1,32,BI_RGB};
            void* pixels=nullptr;
            HBITMAP bmp=CreateDIBSection(dc,&bi,DIB_RGB_COLORS,&pixels,nullptr,0);
            if(mem && bmp) {
                auto prev=SelectObject(mem,bmp);
                self->paint(mem,r.right,r.bottom);
                BitBlt(dc,0,0,r.right,r.bottom,mem,0,0,SRCCOPY);
                SelectObject(mem,prev);
            }
            if(bmp) DeleteObject(bmp);
            if(mem) DeleteDC(mem);
            EndPaint(win,&ps);
            return 0;
        }
        }
        return DefWindowProcW(win,msg,wp,lp);
    }
};
} // namespace unified_panel
