#pragma once
#include "starvation_replay.hpp"
namespace fixture {
using Image=std::vector<float>;
constexpr int w=384,h=224;
inline bool hud(int x,int y) {return x>=120 && x<232 && y>=32 && y<56;}
inline Image frame(float shift,int scene=0,int actor=0,float vertical=0) {
    Image out(w*h*3);
    for(int y=0;y<h;y++) for(int x=0;x<w;x++) {
        float u=x-shift, v=y-vertical;
        float l=.43f+.15f*std::sin(.21f*u+.074f*v)+.12f*std::cos(.135f*u-.18f*v)
                     +.1f*std::sin(.57f*u+.21f*v);
        if(scene==1) l=.1f;
        if(scene==2) l=(int(u+200)%6<3)?.2f:.7f;
        if(scene==3 && x>=40+actor && x<88+actor && y>=80 && y<160)
            l=((x-actor)/3%2)?.23f:.9f;
        if(hud(x,y)) l=x%4<2?.95f:.01f;
        for(int c=0;c<3;c++) out[(y*w+x)*3+c]=l;
    }
    return out;
}
} // namespace fixture
