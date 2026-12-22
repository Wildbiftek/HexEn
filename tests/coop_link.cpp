#include "coop_link.hpp"
#include <cassert>
using namespace hexen::coop;
int main() {
    Alignment match;
    assert(!match.local(10) && !match.budget({1,8,1},10));
    for(int i=0;i<4;++i) {
        match.begin(20+i*20,1);
        match.published(37+i*20,true);
    }
    assert(!match.budget({5,40,1},95)); // stale
    match.begin(100,1);
    assert(match.budget({6,48,1},115)==2.75);
    assert(!match.budget({7,56,2},115)); // new target
    assert(!match.local(120));
    match.begin(120,1);
    assert(match.local(135)==2.75);
    match.observe(false); match.observe(false); match.observe(false);
    assert(!match.due(135,3) && match.skip==29);
    match.skip=0;
    match.begin(140,2);
    assert(!match.due(155,3));
    match.published(157,false);
    assert(!match.history);
    auto make=[] {return CreateWindowW(L"STATIC",L"HexEnTest",0,0,0,1,1,HWND_MESSAGE,nullptr,nullptr,nullptr);};
    HWND a=make(),b=make();
    assert(a && b);
    const DWORD pid=GetCurrentProcessId();
    Publisher p;
    Mapping listener,other;
    p.update(a,true);
    assert(!listener.open(a,pid,false));
    p.select(Observe);
    p.update(a,true);
    assert(listener.open(a,pid,false) && listener.mode()==Observe);
    assert(!other.open(b,pid,false));
    assert(!other.open(a,pid+1,false));
    InterlockedIncrement64(&listener.link->frames);
    p.update(a,true);
    assert(p.connected());
    InterlockedIncrement64(&listener.link->faults);
    p.update(a,true);
    assert(!p.connected());
    p.update(a,false);
    assert(listener.mode()==Off);
    p.update(b,true);
    assert(listener.mode()==Off && other.open(b,pid,false));
    assert(other.mode()==Observe);
    listener.close();
    p.select(Adaptive);
    assert(other.mode()==Off);
    p.update(a,true);
    assert(listener.open(a,pid,false) && listener.mode()==Adaptive);
    InterlockedExchange64(&p.link->pulse,((GetTickCount64()-800)<<8)|Adaptive);
    assert(listener.mode()==Off);
    p.update(a,true);
    p.select(Align);
    listener.close();
    p.update(a,true);
    assert(listener.open(a,pid,false) && listener.mode()==Adaptive);
    InterlockedIncrement64(&listener.link->signals);
    assert(p.boundary().signals==1);
    p.select(Local);
    p.update(a,true);
    assert(!p.link && !p.boundary().generation && listener.mode()==Off);
    p.select(Off);
    assert(listener.mode()==Off);
    DestroyWindow(a); DestroyWindow(b);
}
