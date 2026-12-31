#include "foveated_nr.hpp"
#include <cassert>
#include <string>

struct Preset { int pass1_idx; bool is_2x=false,is_tile_ref=false; int pass2_idx=-1; };
struct TestGrid {
    int w,h;
    int grid_w() const { return w; }
    int grid_h() const { return h; }
};

int main() {
    using namespace foveated;
    TestGrid g[]={{320,192},{384,224},{448,256},{512,288},{640,360}};
    std::vector<TestGrid*> engines{g,g+1,g+2,g+3,g+4};
    std::vector<Preset> presets{{3},{1},{4},{0},{2},{1,true},{3,false,true}};
    Layout l;
    Settings s;
    auto resolve_at=[&](int i,bool sync=true,int passes=1) {
        return resolve(presets,engines,i,sync,passes,2880,1800,s,l);
    };
    assert(resolve_at(4)==-1);
    s.enabled=true;
    assert(resolve_at(4)==1 && l.x.reference==410 && l.x.work==384);
    assert(resolve_at(2)==0 && l.x.reference==576 && l.y.reference==360);
    assert(resolve_at(0)==4 && resolve_at(1)==3);
    assert(resolve_at(3)==-1 && resolve_at(5)==-1 && resolve_at(6)==-1);
    assert(resolve_at(2,false)==-1 && resolve_at(4,true,2)==-1);
    auto original=s;
    s.single=Single::Grid384;
    assert(!s.same_geometry(original));
    assert(resolve_at(0)==1 && l.x.reference==461 && l.x.work==384);
    assert(resolve_at(4)==1 && l.y.work==224);
    for (int i:{1,2,3,5,6}) assert(resolve_at(i)==-1);
    presets[1].is_tile_ref=true;
    assert(resolve_at(0)==-1);
    presets[1].is_tile_ref=false;
    s.single=Single::Grid320;
    assert(resolve_at(4)==3 && resolve_at(0)==3);
    assert(resolve_at(4,false)==-1 && resolve_at(0,true,2)==-1);
    assert(protected_span(60,512,320)==40 && protected_span(60,461,320)==51);
    assert(protected_span(60,288,192)==46 && protected_span(20,288,192)==20);
    assert(s.width==60 && s.height==60);
    // Super640: native 640x360 filter with effective 800x450 center (1.25x = +56% center pixels).
    s.single=Single::Super640;
    assert(std::string(name(Single::Super640))=="800");
    assert(resolve_at(2)==2 && l.x.reference==720 && l.y.reference==450 && l.x.work==640 && l.y.work==360);
    assert(resolve_at(2,false)==-1 && resolve_at(2,true,2)==-1); // Sync 1x only
    for (int i:{0,1,3,4,5,6}) assert(resolve_at(i)==-1);       // 1x 640 only
    assert(resolve(presets,engines,2,true,1,1920,1080,s,l)==2 && l.x.reference==800 && l.y.reference==450 && l.x.work==640 && l.y.work==360);
    assert(resolve(presets,engines,2,true,1,3440,1440,s,l)==2 && l.x.reference==800 && l.x.work==640 && l.y.work==l.y.reference);
    s=original;
    presets[0].is_2x=true;
    assert(resolve_at(2)==-1); // No 640 to 448 jump.
    s={true,0,255,-100,100,true,true};
    s.normalize();
    assert(s.width==20 && s.height==75 && s.x==-38 && s.y==10);
    auto t=s; t.preview=t.outline=false;
    assert(t.same_geometry(s) && !(t==s));
    t.x++;
    assert(!t.same_geometry(s));

    // The same preset can dispatch installed graphs without a ladder entry for that pair.
    presets[0].is_2x=false;
    presets.push_back({3,true,false,3});
    presets.push_back({1,true,false,3});
    presets.push_back({0,true,false,1});
    auto size=[&](int i){return Grid{g[i].w,g[i].h};};
    s={true};
    auto plan=[&](Pair mode,int selected=7) {
        s.pair=mode;
        return plan_pair(presets,size,selected,2880,1800,s);
    };
    assert(!plan(Pair::Off).active() && !plan(Pair::First,9).active());
    assert(!plan(Pair::Both,6).active() && !plan(Pair::First,2).active());
    assert(plan(Pair::First,8).first.graph==0 && plan(Pair::Both,8).second.graph==2);
    assert(!plan(Pair::Balanced,8).active());
    for (unsigned i=0;i<std::size(policies);++i) {
        auto mode=static_cast<Pair>(i);
        auto sync=plan(mode);
        auto async=plan_pair(presets,size,7,2880,1800,s,false);
        const bool supported=mode==Pair::First || mode==Pair::Balanced || mode==Pair::Dense;
        assert(async.active()==supported);
        // Step 7: output_warped() is false for 2x Async foveation (pass-2 output grid is uniform),
        // and true for 2x Both/Mixed/Fast where pass-2 is also foveated.
        if (supported) {
            assert(async.first.graph==sync.first.graph && async.first.density==sync.first.density);
            assert(!async.shared() && !async.second.warped() && !async.output_warped());
            assert(async.second.graph==presets[7].pass2_idx);
        } else if (sync.active()) {
            assert(sync.second.warped() && sync.output_warped());
        }
        // Single-pass plan with warped first leg (second.graph < 0) has output_warped() == true.
        {
            Plan p1{};
            p1.first.graph = 1; p1.first.density = 2;
            assert(p1.active() && p1.output_warped());
            Plan p0{};
            assert(!p0.active() && !p0.output_warped());
        }
        assert(!plan_pair(presets,size,0,2880,1800,s,false).active()); // 1x
        assert(!plan_pair(presets,size,6,2880,1800,s,false).active()); // tile
        s.enabled=false;
        assert(!plan_pair(presets,size,7,2880,1800,s,false).active());
        s.enabled=true;
    }
    s.pair=Pair::First;
    auto mixed=plan_pair(presets,size,8,1920,1080,s,false);
    assert(mixed.first.graph==0 && mixed.second.graph==3 && !mixed.second.warped());
    auto first=plan(Pair::First);
    assert(first.first.graph==2 && first.first.density==3 && !first.second.warped());
    auto balanced=plan(Pair::Balanced);
    assert(balanced.first.graph==1 && balanced.first.density==2 && balanced.second.graph==3);
    auto dense=plan(Pair::Dense);
    assert(dense.first.graph==1 && dense.first.density==3 && dense.second.graph==3);
    assert(plan(Pair::Both).shared() && plan(Pair::Both).first.graph==2);
    assert(plan(Pair::Fast).shared() && plan(Pair::Fast).first.graph==1);
    presets[4].is_2x=true; // Short ladder without 448
    assert(!plan(Pair::Balanced).active() && !plan(Pair::First).active());
    assert(plan(Pair::Dense).first.graph==1);
    presets[4].is_2x=false;
    s.width=75;
    assert(!plan(Pair::Dense).active());
    for (int x : {-12,0,12}) for (Pair mode : {Pair::First,Pair::Balanced,Pair::Mixed,Pair::Both,Pair::Fast}) {
        s.x=x; s.normalize();
        auto pair=plan(mode);
        assert(pair.active());
        auto& src=pair.first.map.x;
        const Axis* dst=pair.second.warped()? &pair.second.map.x:nullptr;
        int n=dst?dst->work:461;
        double last=-1;
        for(int c=-3;c<n+3;c++) {
            float b=bridge(c+4,4,n,dst,2,src);
            assert(b>=last && b>=2 && b<=src.work+1);
            last=b;
            if(c<0 || c>=n) continue;
            if(pair.shared()) assert(std::abs(b-(c+2))<.0001);
            if(b>2 && b<src.work+1) {
                double scene=src.transform(b-1.5,true)/src.reference;
                double expected=dst?dst->transform(c+.5,true)/dst->reference:(c+.5)/n;
                assert(std::abs(scene-expected)<.00001);
            }
        }
    }
    t=s; t.pair=Pair::Off;
    assert(!s.same_geometry(t));

    for (int i=1;i<5;i++) for (int w:{1280,1921,2880,3440})
    for (int size:{20,45,60,75}) for (int shift:{-38,0,38}) {
        const int h=w==2880 ? 1800 : 1080;
        s={true,uint8_t(size),uint8_t(size),int8_t(shift),int8_t(-shift)};
        assert(l.build(w,h,g[i].w,g[i].h,g[i-1].w,g[i-1].h,s));
        auto check=[](const Axis& ax,int n,int grid) {
            assert(std::abs(ax.transform(0,false))<1e-8);
            assert(std::abs(ax.transform(ax.reference,false)-ax.work)<1e-8);
            assert(ax.translation==std::floor(ax.translation));
            std::vector<int> a(ax.work),b(ax.work),lo(n),hi(n);
            std::vector<float> f(n);
            ax.tables(n,(grid-ax.work)/2,grid,a,b,lo,hi,f);
            for (int j=0;j<ax.work;j++) {
                assert(0<=a[j] && a[j]<=b[j] && b[j]<n);
                if (j) assert(b[j-1]<=a[j]);
            }
            double last=-1;
            for (int j=0;j<n;j++) {
                double u=(j+.5)*ax.reference/n;
                double p=ax.transform(u,false);
                assert(p>last && std::abs(ax.transform(p,true)-u)<1e-8);
                if (u>=ax.left && u<=ax.right) assert(std::abs(p-u-ax.translation)<1e-8);
                assert(lo[j]>=0 && hi[j]<grid && f[j]>=0 && f[j]<=1);
                last=p;
            }
        };
        check(l.x,w,g[i-1].w);
        check(l.y,h,g[i-1].h);
        if (i==4) {
            s.single=Single::Super640;
            const int best=resolve(presets,engines,2,true,1,w,h,s,l);
            assert(best==2 && l.x.work<=640 && l.y.work<=360 && (l.x.reference>640 || l.y.reference>360));
            check(l.x,w,640);
            check(l.y,h,360);
            // r39 Track 3: default Async blocks 1x foveation; allow_async_1x=true enables both Step (640->512) and Super640!
            assert(resolve(presets,engines,2,false,1,w,h,s,l)==-1);
            assert(resolve(presets,engines,2,false,1,w,h,s,l,true)==2);
            s.single=Single::Step;
            assert(resolve(presets,engines,2,false,1,w,h,s,l)==-1);
            assert(resolve(presets,engines,2,false,1,w,h,s,l,true)==0);
        }
        if (i==2 || i==3) for (int target:{0,1}) {
            s.single=target ? Single::Grid384 : Single::Grid320;
            const int best=resolve(presets,engines,i==2 ? 4 : 0,true,1,w,h,s,l);
            assert(best==(target ? 1 : 3));
            check(l.x,w,g[target].w);
            check(l.y,h,g[target].h);
            for (const Axis* ax:{&l.x,&l.y}) {
                const double center=ax->right-ax->left;
                assert(8*(ax->work-center)>=3*(ax->reference-center)-1e-7);
            }
        }
    }
}
