#pragma once
// Numeric, per-window lease shared by the ARM64 player and the x64 add-on.
// No addresses, paths, game images, IPC commands or process handles.
#include <windows.h>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <atomic>
#include "coop_alignment.hpp"

namespace hexen::coop {
enum Mode : DWORD { Off, Observe, Limit, Adaptive, Align, Local };
struct alignas(8) Link {
    volatile LONG64 pulse, frames, groups, signals, waits, elapsed_us, timeouts, faults, idle;
};
static_assert(sizeof(Link)==72);

struct Mapping {
    HANDLE file=nullptr;
    Link* link=nullptr;
    HWND window=nullptr;
    DWORD pid=0;
    Mapping()=default;
    Mapping(const Mapping&)=delete;
    Mapping& operator=(const Mapping&)=delete;
    ~Mapping() { close(); }
    void close() {
        if(link) UnmapViewOfFile(link);
        if(file) CloseHandle(file);
        file=nullptr; link=nullptr; window=nullptr; pid=0;
    }
    bool open(HWND hwnd,DWORD owner,bool create) {
        if(link && hwnd==window && owner==pid) return true;
        close();
        if(!hwnd || !owner) return false;
        wchar_t name[88];
        std::swprintf(name,88,L"Local\\HexEn.Queue.1.%lu.%llx",owner,
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)));
        if(create) {
            file=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(Link),name);
            if(file && GetLastError()==ERROR_ALREADY_EXISTS) { close(); return false; }
        } else file=OpenFileMappingW(FILE_MAP_READ|FILE_MAP_WRITE,FALSE,name);
        if(!file) return false;
        link=static_cast<Link*>(MapViewOfFile(file,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(Link)));
        if(!link) { close(); return false; }
        window=hwnd; pid=owner;
        return true;
    }
    Mode mode() const {
        auto token=link?static_cast<ULONGLONG>(InterlockedCompareExchange64(&link->pulse,0,0)):0;
        if(!token || GetTickCount64()-(token>>8)>750 || (token&255)>Adaptive) return Off;
        return Mode(token&255);
    }
};
struct Publisher : Mapping {
    std::atomic<Mode> policy{Off};
    LONG64 lastFrame=0;
    uint64_t generation=1;
    Boundary boundary() {
        std::unique_lock<std::mutex> lock(guard,std::try_to_lock);
        if(!lock || policy!=Align || !link || mode()!=Adaptive ||
           InterlockedCompareExchange64(&link->faults,0,0)) return {};
        return {uint64_t(InterlockedCompareExchange64(&link->frames,0,0)),
                uint64_t(InterlockedCompareExchange64(&link->signals,0,0)),generation};
    }
    ULONGLONG seen=0;
    bool failed=false;
    void select(Mode choice) {
        std::lock_guard<std::mutex> lock(guard);
        stop(); retry=0; policy=choice;
    }
    bool connected() {
        std::lock_guard<std::mutex> lock(guard);
        return link && mode()!=Off && seen && GetTickCount64()-seen<750 && !failed;
    }
    std::mutex guard;
    ULONGLONG retry=0;
    void update(HWND target,bool active) {
        if(policy==Off || policy==Local) return;
        std::lock_guard<std::mutex> lock(guard);
        if(policy==Off || policy==Local) return;
        DWORD owner=0;
        if(target) GetWindowThreadProcessId(target,&owner);
        if(link && (target!=window || pid!=owner)) { stop(); retry=0; }
        const auto now=GetTickCount64();
        if(!link && (!active || !target || now<retry)) return;
        if(!open(target,owner,true)) { retry=now+500; return; }
        const auto wire=policy==Align?Adaptive:policy.load();
        InterlockedExchange64(&link->pulse,active?LONG64((now<<8)|wire):0);
        const auto count=InterlockedCompareExchange64(&link->frames,0,0);
        if(count!=lastFrame) { lastFrame=count; seen=now; }
        failed=InterlockedCompareExchange64(&link->faults,0,0)!=0;
    }
    void stop() {
        ++generation; lastFrame=seen=0; failed=false;
        if(link) InterlockedExchange64(&link->pulse,0);
        close();
    }
    ~Publisher() { stop(); }
};
}
