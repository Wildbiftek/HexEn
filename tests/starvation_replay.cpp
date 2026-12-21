#include "starvation_fixture.hpp"
#include <chrono>
#include <string>
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif
#include <cstdio>
#include <cassert>
using namespace hexen::replay;
using namespace fixture;
struct Error {double hold=0, warp=0, hud_error=0;};
Error score(const Image& c,const Image& truth,const Bridge& b,Step s,float gain,Image* output=nullptr) {
    Error e;
    for(int y=0;y<h;y++) for(int x=0;x<w;x++) {
        int i=y*w+x;
        float v=c[i*3],q=x-s.x*gain,r=y-s.y*gain;
        int a=int(std::floor(q)),d=int(std::floor(r)),k=d*w+a;
        float moved=v;
        if(s.valid && a>=0 && a+1<w && d>=0 && d+1<h && b.mask[i] &&
           b.mask[k] && b.mask[k+1] && b.mask[k+w] && b.mask[k+w+1]) {
            const float hi=c[k*3]*(a+1-q)+c[(k+1)*3]*(q-a);
            const float lo=c[(k+w)*3]*(a+1-q)+c[(k+w+1)*3]*(q-a);
            moved=hi*(d+1-r)+lo*(r-d);
        }
        if(output) (*output)[i]=moved;
        e.hold+=std::abs(v-truth[i*3]);
        e.warp+=std::abs(moved-truth[i*3]);
        if(hud(x,y)) e.hud_error+=std::abs(moved-v);
    }
    e.hold/=w*h;
    e.warp/=w*h;
    return e;
}
// Optional visual replay. The withheld target is used only to score
// the prediction, never by the estimator. Emit grayscale planes on stdout.
int main(int argc,char** argv) {
    std::setbuf(stdout,nullptr);
    Bridge b;
    auto test=[&](const Image& a,const Image& prev,const Image& current,double time=110) {
        return b.predict({a,1,0},{prev,1,33},{current,1,66},time);
    };
    if (argc==2 && std::string(argv[1])=="--preview") {
#ifdef _WIN32
        if (_setmode(_fileno(stdout),_O_BINARY)==-1) return 4;
#endif
        std::vector<unsigned char> plane(w*h);
        auto emit=[&](const auto& src,int stride,float gain) {
            for(int i=0;i<w*h;++i)
                plane[i]=static_cast<unsigned char>(std::clamp(std::round(gain*src[i*stride]),0.f,255.f));
            return std::fwrite(plane.data(),1,plane.size(),stdout)==plane.size();
        };
        for(int scene:{0,3}) for(float rate:{2.5f,-4.f}) {
            auto a=frame(0,scene),p=frame(rate,scene,-2),c=frame(2*rate,scene,-4);
            auto step=test(a,p,c);
            if(!step.valid) return 2;
            if(!emit(a,3,255)||!emit(p,3,255)||!emit(c,3,255)) return 3;
            for(float gain:{.5f,1.f}) {
                Image output(w*h);
                score(c,c,b,step,gain,&output);
                if(!emit(output,1,255)) return 3;
            }
            if(!emit(b.mask,1,255)) return 3;
            for(int next:{3,2,1}) if(!emit(frame(rate*next,scene,-6),3,255)) return 3;
        }
        return 0;
    }
    for (float rate : {3.f,2.5f,-4.f}) {
        for(int scene:{0,3}) {
            auto a=frame(0,scene),p=frame(rate,scene,-2),c=frame(2*rate,scene,-4);
            auto step=test(a,p,c,110);
            auto truth=frame(3*rate,scene,-6);
            auto good=score(c,truth,b,step,1);
            auto stop=score(c,c,b,step,1);
            auto reverse=score(c,p,b,step,1);
            auto half=score(c,truth,b,step,.5f);
            std::printf("pan %.1f actor %d dx %.3f dy %.3f hold %.6f warp %.6f half %.6f stop %.6f reverse %.6f vs %.6f hud %.3f\n",
                rate,scene,step.x,step.y,good.hold,good.warp,half.warp,stop.warp,reverse.warp,reverse.hold,good.hud_error);
            assert(step.valid && std::abs(step.x-rate)<.35 && step.y==0);
            assert(good.warp<.6*good.hold && !good.hud_error && !stop.hold && stop.warp>0);
            assert(!test(a,p,c,170).valid && !test(a,p,c,75).valid);
            assert(!test(a,p,p).valid && !test(a,p,a).valid);
            assert(!test(a,p,frame(0,1)).valid);
            assert(!b.predict({a,1,0},{p,1,33},{c,2,66},110).valid);
            assert(!b.predict({a,1,0},{p,1,20},{c,1,66},128).valid);
            assert(!test(a,p,c,105).valid);
            assert(std::none_of(b.mask.begin(),b.mask.end(),[](uint8_t i){return i!=0;}));
        }
    }
    assert(!test(frame(0,2),frame(2,2),frame(4,2),110).valid);
    auto a=frame(0),p=frame(3),c=frame(6);
    auto diagonal=frame(4,0,0,-4);
    auto direction=test(a,frame(2,0,0,-2),diagonal);
    auto error=score(diagonal,frame(6,0,0,-6),b,direction,1);
    assert(direction.valid && direction.x==2 && direction.y==-2);
    assert(error.warp<.5*error.hold && !error.hud_error);
    // A rate change that already occurred must suppress extrapolation.
    assert(!test(a,p,frame(9)).valid);
    auto start=std::chrono::steady_clock::now();
    int valid=0;
    for(int i=0;i<100;i++) valid+=test(a,p,c,110).valid;
    double us=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count()/100;
    std::printf("%d/100 estimates mean %.2f us\n",valid,us);
    return valid==100 ? 0 : 1;
}
