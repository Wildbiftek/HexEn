// Standalone ARM64 offline benchmark. Input is pairs of generated BGRA8
// Sync results on stdin. No capture, models, swap chain or live player state.
#define NOMINMAX
#include "returnal_fast_pool.hpp"
#include <arm_neon.h>
#include <climits>
#include <cstring>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <io.h>

#include "sync_midpoint.hpp"
using namespace hexen::midpoint;
int main(int argc,char** argv) {
    if(argc!=2 || (std::strcmp(argv[1],"1") && std::strcmp(argv[1],"3"))) return 2;
    const int scale=argv[1][0]-'0',w=960*scale,h=600*scale;
    _setmode(_fileno(stdin),_O_BINARY);
    _setmode(_fileno(stdout),_O_BINARY);
    Buffer a(w*h),b(w*h),out(w*h);
    returnal_fast::ThreadPool pool(4);
    for(;;) {
        const auto got=std::fread(a.data(),4,a.size(),stdin);
        if(!got && std::feof(stdin)) return 0;
        if(got!=a.size() || std::fread(b.data(),4,b.size(),stdin)!=b.size()) return 3;
        using Clock=std::chrono::steady_clock;
        bool ok=false;
        for(int iter=0;iter<6;++iter) {
            auto start=Clock::now();
            ok=midpoint(a,b,out.data(),w,h,pool);
            double ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
            if(iter && std::fwrite(&ms,sizeof(ms),1,stdout)!=1) return 4;
        }
        if(std::putc(int(ok),stdout)==EOF ||
           std::fwrite(ok?out.data():a.data(),4,a.size(),stdout)!=a.size() || std::fflush(stdout)) return 4;
    }
}
