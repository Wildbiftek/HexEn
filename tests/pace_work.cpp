// Standalone x64 frame-work simulator. No capture, GPU work or game process access.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

static double seconds() {
    static const double freq=[] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return double(f.QuadPart); }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart/freq;
}

int main(int argc,char** argv) {
    const int iterations=argc==2 && std::string(argv[1])=="--near-budget" ? 3900000 : 1800000;
    static_assert(sizeof(void*)==8);
    USHORT process=0,machine=0;
    if (!IsWow64Process2(GetCurrentProcess(),&process,&machine) ||
        machine!=IMAGE_FILE_MACHINE_ARM64) return 2;
    constexpr int count=12;
    std::array<unsigned,count> checksum{};
    std::mutex mu;
    std::condition_variable wake, done;
    unsigned generation=0;
    int pending=0;
    bool stop=false;
    std::vector<std::thread> threads;
    for(int i=0;i<count;++i) threads.emplace_back([&,i] {
        unsigned seen=0, v=42+i;
        std::unique_lock<std::mutex> lock(mu);
        for(;;) {
            wake.wait(lock,[&]{return stop || seen!=generation;});
            if(stop) break;
            seen=generation;
            lock.unlock();
            for(int k=0;k<iterations;++k) v=(v^(v>>11))*1664525u+1013904223u;
            checksum[i]=v;
            lock.lock();
            if (!--pending) done.notify_one();
        }
    });
    HANDLE timer=CreateWaitableTimerExW(nullptr,nullptr,2,TIMER_ALL_ACCESS);
    std::vector<std::array<double,2>> rows;
    rows.reserve(16000);
    const double start=seconds();
    double next=start;
    // The parent sends one byte to request shutdown. A missing parent also
    // closes the pipe. Keep an independent hard time limit.
    for (;;) {
        DWORD ready=0;
        if (!PeekNamedPipe(GetStdHandle(STD_INPUT_HANDLE),nullptr,0,nullptr,&ready,nullptr)
            || ready || seconds()-start>120) break;
        double delay=next-seconds();
        if (timer && delay>0) {
            LARGE_INTEGER due{};
            due.QuadPart=-1-LONGLONG(delay*10000000);
            if (SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE)) WaitForSingleObject(timer,100);
        }
        const double begin=seconds();
        {
            std::unique_lock<std::mutex> lock(mu);
            ++generation;
            pending=count;
            wake.notify_all();
            done.wait(lock,[&]{return !pending;});
        }
        const double finish=seconds();
        rows.push_back({finish,1000*(finish-begin)});
        next+=1.0/120;
        if(next<finish) next=finish;
    }
    {std::lock_guard<std::mutex> lock(mu);stop=true;}
    wake.notify_all();
    for(auto& t:threads) t.join();
    if(timer) CloseHandle(timer);
    unsigned sum=0;
    for(unsigned v:checksum) sum^=v;
    std::printf("%u %u %u\n",process,machine,sum);
    for(const auto& r:rows) std::printf("%.7f %.5f\n",r[0],r[1]);
}
