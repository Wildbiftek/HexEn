// Short-lived ETW timing probe. Elevate this binary only, never the player.
// The optional GPU-only build also recognises the two named synthetic fixtures.
// Nothing from unrelated processes is written to disk. No ETL, stacks, paths,
// GPU handles, command lines, pixels or general event payloads are stored.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <tlhelp32.h>
#ifdef HEXEN_LPAC_PAIR
#include <tdh.h>
#endif
#include <cstdio>
#include <cstring>
#include <thread>
#include <mutex>
#include <string>
#include <map>
#include <vector>
#include <unordered_map>

namespace {
#ifdef HEXEN_DXGI_CLOCK
const GUID dxgi{0xca11c036,0x0102,0x4a2d,{0xa6,0xad,0xf0,0x3c,0xfe,0xd5,0xd3,0xc9}};
#endif
const GUID dxg{0x802ec45a,0x1e99,0x4b83,{0x99,0x20,0x87,0xc9,0x82,0x77,0xba,0x9d}};
const GUID thread_provider{0x3d6fa8d1,0xfe05,0x11d0,{0x9d,0xda,0,0xc0,0x4f,0xd7,0xba,0x7c}};
const GUID cpu_id{0x5facb801,0x37b6,0x4512,{0xa4,0x5f,0xaf,0xe4,0x71,0xd2,0xca,0x19}};
std::mutex lock;
std::unordered_map<DWORD,DWORD> owners;
std::map<DWORD,ULONGLONG> players;
std::map<ULONGLONG,std::pair<DWORD,DWORD>> contexts;
struct Row { LONGLONG tick; DWORD pid,tid,kind,context,seq,detail; };
std::vector<Row> rows;
DWORD target_pid=0;
DWORD target_pid2=0;
bool include_dwm=false;
bool gpu_only=false;
bool overflow=false;
#ifdef HEXEN_LPAC_PAIR
bool tdh_read_u64(EVENT_RECORD* ev, const wchar_t* name, ULONGLONG& out) {
    PROPERTY_DATA_DESCRIPTOR pdd{};
    pdd.PropertyName = reinterpret_cast<ULONGLONG>(name);
    pdd.ArrayIndex = ULONG_MAX;
    ULONG sz = 0;
    if (TdhGetPropertySize(ev, 0, nullptr, 1, &pdd, &sz) != ERROR_SUCCESS) return false;
    if (sz != 4 && sz != 8) return false;
    ULONGLONG val = 0;
    if (TdhGetProperty(ev, 0, nullptr, 1, &pdd, sz, reinterpret_cast<PBYTE>(&val)) != ERROR_SUCCESS) return false;
    out = (sz == 4) ? ULONGLONG(DWORD(val)) : val;
    return true;
}
#endif

bool discover() {
    HANDLE h=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
    if (h==INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W p{sizeof(p)};
    std::vector<DWORD> ids;
    if (Process32FirstW(h,&p)) do {
#ifdef HEXEN_LPAC_PAIR
        if ((target_pid && p.th32ProcessID==target_pid) || (target_pid2 && p.th32ProcessID==target_pid2))
            ids.push_back(p.th32ProcessID);
#elif defined(HEXEN_ASYNC_PLAYER)
        if (!_wcsicmp(p.szExeFile,L"hexen_async.exe") || p.th32ProcessID==target_pid)
            ids.push_back(p.th32ProcessID);
#else
        if (!_wcsicmp(p.szExeFile,L"universal_hexagon_overlay.exe")
            || (target_pid && p.th32ProcessID==target_pid)
            || (include_dwm && !_wcsicmp(p.szExeFile,L"dwm.exe"))
#ifdef HEXEN_CARD
            || !_wcsicmp(p.szExeFile, HEXEN_CARD) || !_wcsicmp(p.szExeFile, HEXEN_PULSE)
#endif
        ) ids.push_back(p.th32ProcessID);
#endif
    } while (Process32NextW(h,&p));
    CloseHandle(h);
    std::lock_guard<std::mutex> guard(lock);
    const auto now=GetTickCount64();
    for (auto id:ids) players[id]=now;
    // ETW delivers completed buffers late. Keep the last two seconds of IDs.
    for (auto it=players.begin();it!=players.end();) {
        if (now-it->second>2500) it=players.erase(it);
        else ++it;
    }
    for (auto it=owners.begin();it!=owners.end();) {
        if (!players.count(it->second)) it=owners.erase(it);
        else ++it;
    }
#ifndef HEXEN_CARD
    if (!gpu_only && !ids.empty()) {
        h=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
        if (h!=INVALID_HANDLE_VALUE) {
            THREADENTRY32 t{sizeof(t)};
            if (Thread32First(h,&t)) do {
                if (players.count(t.th32OwnerProcessID)) owners[t.th32ThreadID]=t.th32OwnerProcessID;
            } while (Thread32Next(h,&t));
            CloseHandle(h);
        }
    }
#endif
    return !ids.empty();
}
void WINAPI record(EVENT_RECORD* ev) {
    const auto& head=ev->EventHeader;
    const auto& desc=head.EventDescriptor;
    if (!ev->UserData) return;
    const auto* bytes=static_cast<const unsigned char*>(ev->UserData);
    auto u32=[&](int offset) { DWORD v; std::memcpy(&v,bytes+offset,4); return v; };
    auto emit=[&](DWORD pid,DWORD tid,DWORD kind,DWORD ctx=0,DWORD seq=0,DWORD detail=0) {
        if (rows.size()>=2000000) { overflow=true; return; }
        rows.push_back({head.TimeStamp.QuadPart,pid,tid,kind,ctx,seq,detail});
    };
#ifdef HEXEN_DXGI_CLOCK
    if (head.ProviderId!=dxgi || head.ProcessId!=target_pid || desc.Id!=42) return;
    const int offset=(head.Flags&EVENT_HEADER_FLAG_32_BIT_HEADER) ? 4 : 8;
    if(ev->UserDataLength<offset+8) { overflow=true; return; }
    if(u32(offset)&1u) return; // DXGI_PRESENT_TEST
    ULONGLONG address=0;
    std::memcpy(&address,bytes,offset);
    static std::map<ULONGLONG,DWORD> aliases;
    auto id=aliases.emplace(address,DWORD(aliases.size()+1)).first->second;
    emit(target_pid,0,42,id);
    return;
#endif
    if (head.ProviderId==thread_provider) {
        if ((desc.Opcode!=36 && desc.Opcode!=50) || ev->UserDataLength<8) return;
        std::lock_guard<std::mutex> guard(lock);
        auto cpu=[&](DWORD tid,DWORD type,DWORD state) {
            auto it=owners.find(tid);
            if (it!=owners.end()) emit(it->second,tid,type,0,0,state);
        };
        if (desc.Opcode==50) cpu(u32(0),50,0);
        else {
            cpu(u32(4),37,ev->UserDataLength>=15 ? bytes[14] : 255);
            cpu(u32(0),36,0);
        }
    } else if (head.ProviderId==dxg) {
        const auto id=desc.Id;
#ifdef HEXEN_LPAC_PAIR
        const int width=(head.Flags&EVENT_HEADER_FLAG_32_BIT_HEADER) ? 4 : 8;
        if (id==22) {
            std::lock_guard<std::mutex> guard(lock);
            if (!players.count(head.ProcessId)) return;
            emit(head.ProcessId,head.ThreadId,22,0,0,ev->UserDataLength>=4 ? u32(0) : 0);
            return;
        }
        if (id==30 || id==422) {
            std::lock_guard<std::mutex> guard(lock);
            if (!players.count(head.ProcessId)) return;
            ULONGLONG ctx=0;
            if (!tdh_read_u64(ev, L"hContext", ctx) && !tdh_read_u64(ev, L"hHwQueue", ctx) && ev->UserDataLength>=DWORD(width))
                std::memcpy(&ctx,bytes,width);
            DWORD alias=0;
            if (ctx) {
                auto& key=contexts[ctx];
                static DWORD serial=0;
                if (key.first!=head.ProcessId) key={head.ProcessId,++serial};
                alias=key.second;
            }
            ULONGLONG node=0;
            DWORD detail=tdh_read_u64(ev, L"NodeOrdinal", node) ? DWORD(node) : 0xFFFFFFFFu;
            emit(head.ProcessId,head.ThreadId,id,alias,0,detail);
            return;
        }
#else
        const int width=(head.Flags&EVENT_HEADER_FLAG_32_BIT_HEADER) ? 4 : 8;
#endif
        // DxgKrnl manifest on Windows 11 ARM64 uses v1 for DMA start
        // and queue start/stop, but v0 for DMA stop. Prefixes are packed.
        if (id<175 || id>180 || desc.Version>1) return;
        const int pos=id==175 ? 2*width+12 : id<178 ? width+12 : width+4;
        if (ev->UserDataLength<pos+4) return;
        std::lock_guard<std::mutex> guard(lock);
        ULONGLONG context=0;
        std::memcpy(&context,bytes,width);
        if (id==178 && !players.count(head.ProcessId)) {
            contexts.erase(context);
            return;
        }
        if (id==178) {
            auto& key=contexts[context];
            static DWORD serial=0;
            if (key.first!=head.ProcessId) key={head.ProcessId,++serial};
        }
        auto it=contexts.find(context);
        if (id==175) {
            ULONGLONG queueContext=0;
            std::memcpy(&queueContext,bytes+width,width);
            if (contexts.count(queueContext)) it=contexts.find(queueContext);
        }
        if (it==contexts.end() || !players.count(it->second.first)) return;
        const auto [pid,alias]=it->second;
        if (id==178 && head.ProcessId!=pid) return;
        DWORD detail=id==180 && ev->UserDataLength>=pos+12 ? (u32(pos+4)|u32(pos+8)) : 0;
        if (id==176 && ev->UserDataLength>=pos+8) detail=u32(pos+4);
        emit(pid,id==178 ? head.ThreadId : 0,id,alias,u32(pos),detail);
    }
}
struct Session {
    struct { EVENT_TRACE_PROPERTIES p{}; wchar_t name[128]{}; } props;
    TRACEHANDLE handle=0,reader=INVALID_PROCESSTRACE_HANDLE;
    std::thread pump;
    ULONG status=0, loss=0;
    ULONG start(bool cpu) {
        auto& p=props.p;
        p.Wnode.BufferSize=sizeof(props);
        p.Wnode.Flags=WNODE_FLAG_TRACED_GUID;
        p.Wnode.ClientContext=1;
        p.BufferSize=128;
        p.MinimumBuffers=64;
        p.MaximumBuffers=192;
        p.FlushTimer=1;
        p.LoggerNameOffset=sizeof(p);
        p.LogFileMode=EVENT_TRACE_REAL_TIME_MODE;
        if (cpu) {
            p.Wnode.Guid=cpu_id;
            p.LogFileMode|=EVENT_TRACE_SYSTEM_LOGGER_MODE;
            p.EnableFlags=EVENT_TRACE_FLAG_CSWITCH|EVENT_TRACE_FLAG_DISPATCHER;
        }
        wchar_t name[80];
        swprintf(name,80,L"HexEn-%ls-%lu",cpu ? L"CPU":L"GPU",GetCurrentProcessId());
        TRACEHANDLE created=0;
        auto err=StartTraceW(&created,name,&p);
        if (err) return err;
        handle=created;
        EVENT_TRACE_LOGFILEW log{};
        log.LoggerName=name;
        log.ProcessTraceMode=PROCESS_TRACE_MODE_EVENT_RECORD|PROCESS_TRACE_MODE_REAL_TIME|PROCESS_TRACE_MODE_RAW_TIMESTAMP;
        log.EventRecordCallback=record;
        reader=OpenTraceW(&log);
        if (reader==INVALID_PROCESSTRACE_HANDLE) return GetLastError();
        pump=std::thread([this]{ status=ProcessTrace(&reader,1,nullptr,nullptr); });
        if (!cpu) {
#ifdef HEXEN_DXGI_CLOCK
            // EVENT_FILTER_TYPE_PID (missing in some MinGW SDK headers).
            EVENT_FILTER_DESCRIPTOR filter{reinterpret_cast<ULONGLONG>(&target_pid),sizeof(target_pid),0x80000004u};
            ENABLE_TRACE_PARAMETERS options{};
            options.Version=ENABLE_TRACE_PARAMETERS_VERSION_2;
            options.EnableFilterDesc=&filter;
            options.FilterDescCount=1;
            return EnableTraceEx2(handle,&dxgi,EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                  TRACE_LEVEL_VERBOSE,2,0,2000,&options);
#endif
#ifdef HEXEN_LPAC_PAIR
            const ULONGLONG mask = 0x8841ULL;
#else
            const ULONGLONG mask = 0x8001ULL;
#endif
            return EnableTraceEx2(handle,&dxg,EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                  TRACE_LEVEL_VERBOSE,mask,0,2000,nullptr);
        }
        return 0;
    }
    void stop() {
        if (handle) {
            auto err=ControlTraceW(handle,nullptr,&props.p,EVENT_TRACE_CONTROL_STOP);
            handle=0;
            loss=props.p.EventsLost+props.p.RealTimeBuffersLost;
            if (err) { ++loss; if (reader!=INVALID_PROCESSTRACE_HANDLE) CloseTrace(reader); }
            if (pump.joinable()) pump.join();
            if (!err && reader!=INVALID_PROCESSTRACE_HANDLE) CloseTrace(reader);
        }
    }
    ~Session(){ stop(); }
};
}

// Only send numeric records to the invoking user's local anonymous-security
// pipe. No privileged file writes. The caller cannot issue commands.
int wmain(int argc,wchar_t** argv) {
    if (argc<2 || argc>4 || wcslen(argv[1])!=32 || wcsspn(argv[1],L"0123456789abcdef")!=32) return 1;
#if defined(HEXEN_ASYNC_PLAYER) || defined(HEXEN_DXGI_CLOCK)
    if (argc!=3) return 1; // GPU only, one target PID, no compositor or CPU trace.
#endif
#ifdef HEXEN_LPAC_PAIR
    if (argc<3 || argc>4) return 1; // GPU only, one or two explicit target PIDs.
#endif
    if (argc>=3) {
        if (!argv[2][0] || wcsspn(argv[2],L"0123456789")!=wcslen(argv[2])) return 1;
        target_pid=wcstoul(argv[2],nullptr,10);
        if (!target_pid) return 1;
        gpu_only=true;
    }
    if (argc==4) {
#ifdef HEXEN_LPAC_PAIR
        if (!argv[3][0] || wcsspn(argv[3],L"0123456789")!=wcslen(argv[3])) return 1;
        target_pid2=wcstoul(argv[3],nullptr,10);
        if (!target_pid2) return 1;
#else
        if (_wcsicmp(argv[3],L"dwm")!=0) return 1;
        include_dwm=true;
#endif
    }
    const auto name=std::wstring(L"\\\\.\\pipe\\HexEnTiming-")+argv[1];
    HANDLE out=CreateFileW(name.c_str(),GENERIC_WRITE,0,nullptr,OPEN_EXISTING,
                           SECURITY_SQOS_PRESENT|SECURITY_ANONYMOUS,nullptr);
    if (out==INVALID_HANDLE_VALUE) return 2;
    auto send=[&](const std::string& data) {
        DWORD done=0;
        return WriteFile(out,data.data(),DWORD(data.size()),&done,nullptr) && done==data.size();
    };
    Session cpu,gpu;
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
#if defined(HEXEN_CARD) || defined(HEXEN_LPAC_PAIR)
    const ULONG c=ERROR_NOT_SUPPORTED;
    const auto g=gpu.start(false);
#else
    const ULONG c=gpu_only ? ERROR_NOT_SUPPORTED : cpu.start(true);
    const auto g=gpu.start(false);
#endif
    bool ok=send("start,"+std::to_string(freq.QuadPart)+","+std::to_string(c)+","+std::to_string(g)+"\n");
    auto started=GetTickCount64(),last=started;
#ifdef HEXEN_DXGI_CLOCK
    const auto target=OpenProcess(SYNCHRONIZE,FALSE,target_pid);
    if(target) {
        while(ok && !g && GetTickCount64()-started<89000 &&
              WaitForSingleObject(target,200)==WAIT_TIMEOUT) {
            if(!send("tick\n")) break;
        }
        CloseHandle(target);
    } else overflow=true;
#else
    bool seen=false;
    while (ok && (!c || !g) && GetTickCount64()-started<150000) {
        if (discover()) { seen=true; last=GetTickCount64(); }
#ifdef HEXEN_LPAC_PAIR
        if (seen && GetTickCount64()-last>2500) break;
#else
        if (seen && GetTickCount64()-last>9000) break;
#endif
        Sleep(300);
    }
#endif
    cpu.stop();
    gpu.stop();
    char line[192];
    std::string batch;
    for (const auto& r:rows) {
        std::snprintf(line,sizeof(line),"%lld,%lu,%lu,%lu,%lu,%lu,%lu\n",
                      r.tick,r.pid,r.tid,r.kind,r.context,r.seq,r.detail);
        batch+=line;
        if (batch.size()>=32768) { if (!send(batch)) return 3; batch.clear(); }
    }
    send(batch+"end,"+std::to_string(cpu.loss)+","+std::to_string(gpu.loss)+","+
         std::to_string(cpu.status)+","+std::to_string(gpu.status)+","+std::to_string(overflow)+"\n");
    CloseHandle(out);
    return 0;
}
