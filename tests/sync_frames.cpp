#define NOMINMAX
#include "sync_midpoint.hpp"
#include "local_motion.hpp"
#include <cassert>
#include <random>

// Exercise the actual feature packer and the rejected/expired field paths
// without requiring weights or a V81 device.
struct MockField final : hexen::motion::Batch {
    std::vector<uint16_t> features,output;
    int calls=0;
    bool busy=false,late=true;
    uint16_t* begin(int n) override {
        if(busy) return nullptr;
        features.assign(n*32,0);
        output.assign(n*4,40960); // one pixel diagonally with high confidence
        return features.data();
    }
    const uint16_t* infer() override {
        ++calls;
        return late?nullptr:output.data();
    }
};

int main() {
    hexen::motion::DeadlineBackoff guard;
    guard.observe(false,100);
    assert(guard.allow(130));
    guard.observe(false,130);
    assert(!guard.allow(160) && guard.allow(190));
    guard.observe(false,190);
    assert(!guard.allow(220) && !guard.allow(250) && guard.allow(280));
    guard.observe(true,280);
    assert(guard.allow(310) && guard.late==0 && guard.skipped==3);
    guard.observe(false,320);
    guard.observe(false,350);
    assert(guard.allow(700) && !guard.late);
    // Check vectorized feature scaling including the 25th (scalar) cell.
    uint16_t codes[32];
    hexen::motion::encode(codes,true,[](int x,int y){return ((y+2)*5+x+2)*.03125f;});
    for(int k=0;k<25;++k)
        assert(codes[k]==uint16_t(std::fma(k*.03125f,32768.f/.75f,.5f)));
    assert(codes[25]==0 && codes[26]==32768 && codes[27]==32768 && codes[28]==32768);
    assert(!codes[29] && !codes[30] && !codes[31]);
    returnal_fast::ThreadPool pool(4);
    // Centered roll on an odd-height target, fixed HUD and partial tiles.
    {
        using namespace hexen::midpoint;
        constexpr int width=640,height=403;
        auto frame=[](float t) {
            Buffer out(width*height);
            for(int y=0;y<height;++y) for(int x=0;x<width;++x) {
                float u=(x-width/2)*std::cos(t)+(y-height/2)*std::sin(t);
                float v=(y-height/2)*std::cos(t)-(x-width/2)*std::sin(t);
                int l=112+32*std::sin(.13f*u)+24*std::cos(.19f*v)+12*std::sin(.22f*u-.15f*v);
                if(y>=90 && y<96 && x<228) l=244;
                out[y*width+x]=0xff000000u+0x10101u*l;
            }
            return out;
        };
        auto left=frame(-.026f),right=frame(.026f);
        Buffer out(left.size());
        assert(roll_hint(left,left,width,height)==0);
        assert(std::abs(roll_hint(left,right,width,height)-.052f)<.002f);
        assert(std::abs(roll_hint(right,left,width,height)+.052f)<.002f);
        MotionStats stats;
        assert(midpoint(left,right,out.data(),width,height,pool,nullptr,nullptr,nullptr,nullptr,nullptr,&stats));
        assert(stats.rolls==1 && stats.tiles>100);
        for(int y=90;y<96;++y) for(int x=0;x<228;++x) assert(out[y*width+x]==left[y*width+x]);
        auto other=frame(0);
        for(int i=0;i<width*height;++i) other[i]=left[(i+7)%(width*height)];
        assert(!roll_hint(left,other,width,height));
        // Exercise the same roll path with unclipped HDR endpoints.
        std::vector<__fp16> p(out.size()*4),q(p.size()),dst(p.size()+8,-7);
        for(size_t i=0;i<out.size();++i) {
            p[4*i]=q[4*i]=-.25f;
            p[4*i+1]=(left[i]&255)*.015625f;
            q[4*i+1]=(right[i]&255)*.015625f;
            p[4*i+2]=q[4*i+2]=4;
        }
        assert(midpoint(left,right,nullptr,width,height,pool,p.data(),q.data(),dst.data()));
        for(size_t i=0;i<out.size();++i) assert(dst[4*i]==-.25f && dst[4*i+2]==4);
        assert(dst[p.size()]==-7);
    }
    constexpr int w=112,h=91;
    hexen::midpoint::History history;
    double gap=0;
    // Exercise partial edge tiles, the extra swap chain rows and signed HDR.
    std::vector<uint8_t> pixels(w*h*8);
    auto fp=reinterpret_cast<__fp16*>(pixels.data());
    for(int i=0;i<w*h;i++) {
        fp[4*i]=-.25f; fp[4*i+1]=3.5f; fp[4*i+2]=.25f; fp[4*i+3]=1;
    }
    auto run=[&](int gen,double stamp) {
        return history.make(pixels,w,h,true,1.f,gen,stamp,pool,gap);
    };
    assert(!run(1,10));
    assert(run(1,35) && gap==25);
    assert(history.output.size()==w*(h+2)*8);
    assert(!std::memcmp(history.output.data(),pixels.data(),pixels.size()));
    assert(!run(2,55)); // different target
    assert(!run(2,190)); // stale
    for(int i=0;i<w*h;i++) fp[4*i+2]=.375f;
    assert(run(2,220));
    auto out=reinterpret_cast<const __fp16*>(history.output.data());
    for(int i=0;i<w*h;i++) assert(out[i*4+2]==.3125f);
    std::fill(pixels.begin(),pixels.end(),0);
    assert(!run(2,250)); // cut
    history.reset();
    assert(!history.make(pixels,w,h,false,1.f,2,280,pool,gap));
    assert(history.make(pixels,w,h,false,1.f,2,310,pool,gap));

    MockField fake;
    hexen::midpoint::Buffer a(w*h), b(w*h), expected(w*h), actual(w*h);
    std::vector<hexen::midpoint::Shift> scratch;
    for(int i=0;i<w*h;i++) {
        a[i]=0xff000000u+0x010101u*(50+((i%w)*7+i/w*9)%150);
        b[i]=i%2 ? a[i]+0x030303u : a[i]-0x030303u;
    }
    auto trial=[&](const auto& next) {
        return hexen::midpoint::midpoint(a,next,actual.data(),w,h,pool,
                                        nullptr,nullptr,nullptr,&fake,&scratch);
    };
    assert(trial(a) && fake.calls==0 && a==actual);
    assert(hexen::midpoint::midpoint(a,b,expected.data(),w,h,pool));
    assert(trial(b) && fake.calls==1 && expected==actual);
    auto found=std::find(fake.indices.begin(),fake.indices.end(),6);
    assert(found!=fake.indices.end() && fake.features[32*(found-fake.indices.begin())+28]==32768);
    fake.late=false;
    assert(trial(b) && fake.calls==2 && expected==actual && !fake.accepted);
    // An exactly stationary text stripe inside a moving tile: its
    // cost volume should never be submitted as a refinement candidate.
    auto hud=b;
    for(int j=34;j<42;++j) for(int i=24;i<48;++i) hud[j*w+i]=a[j*w+i];
    assert(trial(hud) && !scratch[6].candidate);
    // The final full tile may have only four pixels of horizontal guard.
    hexen::midpoint::Buffer small_a(76*74,0x00303030),small_b(76*74,0x00373737);
    hexen::midpoint::refine(scratch,small_a,small_b,76,74,pool,fake);
    const int calls=fake.calls;
    fake.busy=true;
    assert(trial(b) && fake.calls==calls && expected==actual);
    assert(!scratch.empty()); // CPU field remains valid when the model is busy.

    // A signed, two-axis pan with odd displacement on either axis must
    // agree at both tap locations. A one-pixel mismatch invalidates only
    // the affected tile. Other exact tiles still bypass the model.
    constexpr int pw=288,ph=192;
    std::mt19937 noise(7);
    hexen::midpoint::Buffer src(pw*ph),dst(pw*ph);
    for(auto& v:src) v=0xff000000u | (noise()&0xffffffu);
    for(int dx:{-7,0,6}) for(int dy:{-4,5}) {
        MockField pan;
        for(int y=0;y<ph;++y) for(int x=0;x<pw;++x)
            dst[((y+dy+ph)%ph)*pw+(x+dx+pw)%pw]=src[y*pw+x];
        auto hint=hexen::midpoint::pan_hint(src,dst,pw,ph);
        assert(hint.x*2+hint.fx==dx && hint.y*2+hint.fy==dy);
        hexen::midpoint::refine(scratch,src,dst,pw,ph,pool,pan);
        assert(pan.pan_frames==1 && pan.pan_tiles>=60 && pan.calls==0);
        dst[(79+hint.y+hint.fy)*pw+78+hint.x+hint.fx]^=1;
        assert(!hexen::midpoint::exact_tile(src,dst,pw,ph,72,72,hint));
        assert(hexen::midpoint::exact_tile(src,dst,pw,ph,144,72,hint));
    }

    // Repeating textures with an independently sampled 4.5 pixel pan.
    // The direction with the nearest competing period used to lose its
    // half-pixel candidate before subpixel scoring.
    {
        using namespace hexen::midpoint;
        constexpr int width=960,height=600;
        Buffer first(width*height),last(width*height),stripe(width*height),shifted(width*height);
        for(int y=0;y<height;++y) for(int x=0;x<width;++x) {
            auto value=[&](int u) {
                return int(105+25*std::sin(.104*u+.07*y)+28*std::cos(.19*u-.14*y)+19*std::sin(.51*u+.11*y));
            };
            const int i=y*width+x;
            first[i]=0xff000000u+0x010101u*value(x);
            last[i]=0xff000000u+0x010101u*((value(x+4)+value(x+5))/2);
            stripe[i]=0xff000000u+0x010101u*((x%8)*19);
            shifted[i]=0xff000000u+0x010101u*(((x+3)%8)*19);
        }
        for(int sign:{-1,1}) {
            auto& left=sign<0?first:last;
            auto& right=sign<0?last:first;
            auto v=pan_hint(left,right,width,height);
            assert(v.x==sign*2 && v.fx==sign && v.quarter_x && !v.y && !v.fy);
            assert(follows_pan(left,right,width,height,240,240,v));
            Buffer same=right;
            for(int j=240;j<264;++j) for(int i=240;i<264;++i) same[j*width+i]=left[j*width+i];
            assert(!follows_pan(left,same,width,height,240,240,v));
        }
        auto ambiguous=pan_hint(stripe,shifted,width,height);
        assert(!ambiguous.x && !ambiguous.y && !ambiguous.fx && !ambiguous.fy);
        Pixel values[]={0xff101010,0xff202020};
        assert(vgetq_lane_u8(sample8(values,1,0,true,false),0)==20);
        __fp16 wide[]={-1,4,2,1, -1,4,2,1, 3,8,6,1};
        auto blend=sample16(wide,1,0,true,false);
        assert(vgetq_lane_f16(blend,4)==0 && vgetq_lane_f16(blend,5)==5);
    }

    // A sparse change past row 512 must still address the original tile.
    // Only that tile is eligible and its independent check rejects the
    // deliberately wrong motion hint.
    constexpr int sw=768,sh=576;
    hexen::midpoint::Buffer big(sw*sh);
    for(int y=0;y<sh;++y) for(int x=0;x<sw;++x)
        big[y*sw+x]=0xff000000u+0x010101u*(50+(x*7+y*9)%150);
    auto changed=big;
    for(int y=18*24-4;y<19*24+4;++y) for(int x=7*24-4;x<8*24+4;++x)
        changed[y*sw+x]+=x%2 ? 0x030303 : -0x030303;
    MockField sparse;
    sparse.late=false;
    hexen::midpoint::refine(scratch,big,changed,sw,sh,pool,sparse);
    assert(sparse.calls==1 && sparse.indices.size()==1 && sparse.indices[0]==18*32+7);
    assert(sparse.features.size()==32 && sparse.features[28]==32768 && !sparse.accepted);
    MockField ranked;
    assert(ranked.choose(1500,[](int i){return i%3?i:0;})==512);
    assert(ranked.eligible==1000 && ranked.overflow==488 && ranked.indices.back()==1499);
    assert(std::is_sorted(ranked.indices.begin(),ranked.indices.end()));
    assert(ranked.choose(768,[](int){return 1;})==512 && ranked.indices.back()==511);
    assert(!ranked.choose(92,[](int){return 0;}) && ranked.indices.empty());
    // Each observed translation fits the search radius while the two-hop
    // displacement exceeds it. The published edit must remain unchanged.
    universal_teacher::LocalMotion motion;
    std::vector<float> original(w*h*3),middle(original.size()),end(original.size());
    std::mt19937 rng(119);
    for(auto& p:original) p=(rng()%256)/255.f;
    for(int y=0;y<h;y++) for(int x=0;x<w;x++) for(int c=0;c<3;c++) {
        middle[(y*w+x)*3+c]=original[(y*w+(x+6)%w)*3+c];
        end[(y*w+x)*3+c]=original[(y*w+(x+12)%w)*3+c];
    }
    const auto edit=original;
    fake.busy=false;
    fake.late=true;
    motion.build(original,edit,middle,w,h,0,0,pool,0,0,&fake);
    assert(fake.pan_tiles>0 && !fake.accepted && edit==original);
    auto lit=middle;
    for(auto& x:lit) x+=.002f;
    const int earlier=fake.calls;
    motion.build(original,edit,lit,w,h,0,0,pool,0,0,&fake);
    assert(fake.calls==earlier && !fake.accepted && edit==original);
    for(auto& x:lit) x+=.006f;
    motion.build(original,edit,lit,w,h,0,0,pool,0,0,&fake);
    assert(fake.calls==earlier+1 && !fake.indices.empty() && edit==original);
    for(size_t i=28;i<fake.features.size();i+=32) assert(fake.features[i]==0);
    motion.observe(original,w,h,10,pool);
    motion.observe(middle,w,h,30,pool);
    motion.observe(end,w,h,50,pool);
    assert(motion.build(original,edit,end,w,h,0,0,pool,10,50));
    assert(motion.traced()>0);
    const auto row=motion.row(edit.data(),32,w*3,false);
    assert(row[32*3]==end[(32*w+32)*3]);
    assert(edit==original);
    motion.clear_path();
    motion.build(original,edit,end,w,h,0,0,pool,10,50);
    assert(motion.traced()==0);
    motion.observe(original,w,h,70,pool);
    motion.observe(middle,w,h,180,pool);
    motion.observe(end,w,h,200,pool);
    motion.build(original,edit,end,w,h,0,0,pool,70,200);
    assert(motion.traced()==0);
}
