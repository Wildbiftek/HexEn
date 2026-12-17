#include "neural_history.hpp"
#include <cassert>

struct Grid {
    int dx=0;
    int grid_w() const {return 64;}
    int grid_h() const {return 64;}
    int field_w() const {return 64;}
    int off_x() const {return 0;}
    int off_y() const {return 0;}
    int fit_w() const {return 64;}
    int fit_h() const {return 64;}
    float out_scale() const {return .01f;}
    int out_zp() const {return 100;}
    bool align_display(const std::vector<float>&,const std::vector<float>&,int& x,int& y,bool,pan::Mode) const {
        x=dx;y=0;return true;
    }
};

int main() {
    using namespace neural;
    Pool pool(4);
    Grid e;
    Config cfg;
    cfg.variant=4; cfg.hold=false; cfg.motion=1;
    cfg.validate();
    std::vector<float> src(3*4096);
    for(int i=0;i<int(src.size());++i) src[i]=.1f+.45f*((i*997)%251)/251;
    std::vector<uint16_t> head(4*4096,140);
    Pass p;
    p.begin(cfg,1,10,.75f);
    assert(!p.prepare(e,src,src,pool));
    p.publish(e,src,src,head.data(),pool);
    const auto first=p.neural;
    for(size_t i=0;i<src.size();++i)
        assert(p.neural[i]==half_store(src[i]+.1f,0));
    p.begin(cfg,2,20,.75f);
    assert(p.prepare(e,src,src,pool));
    // Vector indices are pixels, including the very last vector of a row.
    assert(p.warped==first);
    for(size_t i=0;i<src.size();++i) {
        assert(p.confidence[i/3]==1);
        assert(p.lanes[i]==float(__fp16(src[i]+.5f*(first[i]-src[i]))));
    }
    const auto lanes=p.lanes;
    p.publish(e,src,src,head.data(),pool);
    const auto second=p.neural;
    cfg.hold=true;
    for(int i=3;i<=400;++i) {
        p.begin(cfg,i,i*10,.75f);
        assert(p.prepare(e,src,src,pool) && p.frozen && p.lanes==lanes);
        p.publish(e,src,src,head.data(),pool);
        assert(p.neural==second && p.id==uint64_t(i));
    }
    cfg.hold=false;
    p.begin(cfg,402,4075,.75f);
    assert(p.prepare(e,src,src,pool) && p.confidence[100]==.5f);
    p.begin(cfg,403,4110,.75f);
    assert(!p.prepare(e,src,src,pool));
    std::vector<float> cut(src.size(),1);
    p.begin(cfg,404,4010,.75f);
    assert(!p.prepare(e,cut,cut,pool));
    auto moved=src;
    for(int y=0;y<64;++y) for(int x=1;x<64;++x) for(int c=0;c<3;++c)
        moved[3*(y*64+x)+c]=src[3*(y*64+x-1)+c];
    e.dx=1;
    moved[3*200]=1;
    assert(p.prepare(e,moved,moved,pool));
    assert(!p.confidence[0] && !p.confidence[200] && p.lanes[600]==1);
    assert(p.confidence[1234]==1 && p.warped[3*1234]==second[3*1233]);
    e.dx=10;
    assert(!p.prepare(e,moved,moved,pool));
    p.begin(cfg,400,4010,.75f);
    assert(!p.prepare(e,src,src,pool));
    p.publish(e,src,src,head.data(),pool);
    assert(!p.id);
    for(int sampler:{0,1}) {
        p.cfg.sampler=sampler;
        p.neural.assign(src.size(),.5f);
        assert(std::abs(p.sample(5.5f,63.f,1)-.5f)<1e-6f);
        for(int i=0;i<4096;++i) p.neural[i*3]=float(i%64);
        assert(std::abs(p.sample(4.5f,5,0)-4.5f)<1e-5f);
    }
    assert(half_store(.5004f,0)==.5f && half_store(.5004f,1)>.5f);
    Sequence s;
    assert(!s.begin(false,1,true,1,1,true));
    change(1,4,25);
    assert(s.begin(false,1,true,2,10,true,true));
    s.pass[0].id=2;
    assert(s.pass[1].id==0 && s.pass[0].cfg.strength==.25f);
    assert(s.begin(false,1,true,4,30,true,true) && s.pass[0].prior==2);
    assert(s.begin(false,2,true,5,40,true) && !s.pass[0].id);
    s.pass[0].id=5;
    change(1,4,25);
    assert(s.begin(false,2,true,6,50,true) && !s.pass[0].id);
    s.pass[0].id=6;
    assert(s.begin(false,2,false,7,60,true) && !s.pass[0].id);
    assert(!s.begin(true,2,true,8,70,true));
    assert(!s.begin(false,2,true,9,80,false));
}
