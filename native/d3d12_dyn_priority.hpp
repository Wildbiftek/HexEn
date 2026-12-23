// Read-only probe for Windows HAGS (HwSchMode), D3D12 hardware scheduling queue
// groupings, and ID3D12CommandQueue1 dynamic priority (non-realtime levels only).
#pragma once

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "json.hpp"

#ifndef HEXEN_D3D12_DYNAMIC_PRIORITY_DECLS
#define HEXEN_D3D12_DYNAMIC_PRIORITY_DECLS 1

// Defined explicitly when building against headers older than Agility SDK 1.618+/1.620+.
// SOFT_REALTIME_* (>= 18) and HARD_REALTIME (32) are intentionally omitted: HexEn
// must never request realtime GPU queue priority.
// Non-constexpr runtime casts avoid Clang -Wenum-constexpr-conversion against
// older MinGW d3d12.h enumerator bounds when headers lack Agility SDK 1.618+/1.620+.
inline D3D12_FEATURE hexen_feature_queue_groupings() {
#ifdef D3D12_FEATURE_HARDWARE_SCHEDULING_QUEUE_GROUPINGS
    return D3D12_FEATURE_HARDWARE_SCHEDULING_QUEUE_GROUPINGS;
#else
    D3D12_FEATURE f{};
    const UINT v = 60u;
    std::memcpy(&f, &v, sizeof(f));
    return f;
#endif
}

inline D3D12_COMMAND_QUEUE_FLAGS hexen_flag_allow_dynamic_priority() {
#ifdef D3D12_COMMAND_QUEUE_FLAG_ALLOW_DYNAMIC_PRIORITY
    return D3D12_COMMAND_QUEUE_FLAG_ALLOW_DYNAMIC_PRIORITY;
#else
    D3D12_COMMAND_QUEUE_FLAGS f{};
    const UINT v = 0x2u;
    std::memcpy(&f, &v, sizeof(f));
    return f;
#endif
}

struct HexenFeatureDataHardwareSchedulingQueueGroupings {
    UINT ComputeQueuesPer3DQueue;
};

#ifndef __ID3D12CommandQueue1_INTERFACE_DEFINED__
#define __ID3D12CommandQueue1_INTERFACE_DEFINED__

typedef enum D3D12_COMMAND_QUEUE_PROCESS_PRIORITY {
    D3D12_COMMAND_QUEUE_PROCESS_PRIORITY_NORMAL = 0,
    D3D12_COMMAND_QUEUE_PROCESS_PRIORITY_HIGH = 1,
} D3D12_COMMAND_QUEUE_PROCESS_PRIORITY;

typedef enum D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY {
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_IDLE = 0,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_DEFAULT = 1,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_0 = 2,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_1 = 3,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_2 = 4,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_3 = 5,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_4 = 6,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_5 = 7,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_6 = 8,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_7 = 9,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_8 = 10,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_9 = 11,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_10 = 12,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_11 = 13,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_12 = 14,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_13 = 15,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_14 = 16,
    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_15 = 17,
} D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY;

#if defined(__cplusplus) && !defined(CINTERFACE)
MIDL_INTERFACE("3a3c3165-0ee7-4b8e-a0af-6356b4c3bbb9")
ID3D12CommandQueue1 : public ID3D12CommandQueue {
public:
    virtual HRESULT STDMETHODCALLTYPE SetProcessPriority(
        D3D12_COMMAND_QUEUE_PROCESS_PRIORITY Priority) = 0;

    virtual HRESULT STDMETHODCALLTYPE GetProcessPriority(
        D3D12_COMMAND_QUEUE_PROCESS_PRIORITY* pOutValue) = 0;

    virtual HRESULT STDMETHODCALLTYPE SetGlobalPriority(
        D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY Priority) = 0;

    virtual HRESULT STDMETHODCALLTYPE GetGlobalPriority(
        D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY* pOutValue) = 0;
};
#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL(ID3D12CommandQueue1, 0x3a3c3165, 0x0ee7, 0x4b8e, 0xa0, 0xaf, 0x63, 0x56, 0xb4, 0xc3, 0xbb, 0xb9)
#endif
#endif

#endif  // __ID3D12CommandQueue1_INTERFACE_DEFINED__
#endif  // HEXEN_D3D12_DYNAMIC_PRIORITY_DECLS

namespace hexen {
namespace d3d12_dyn {

inline std::string fmt_hr(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08lx", static_cast<unsigned long>(hr));
    return buf;
}

inline const GUID& creator_guid() {
    static const GUID kHexenDynQueueCreatorId = {
        0x7f4a8c12, 0x51e3, 0x4b9d, {0x92, 0x17, 0x48, 0x61, 0x58, 0x45, 0x4e, 0x23}
    };
    return kHexenDynQueueCreatorId;
}

inline nlohmann::json probe_windows_hags() {
    DWORD value = 0;
    DWORD cb = sizeof(value);
    const LONG rc = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",
        L"HwSchMode",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &cb);
    if (rc == ERROR_FILE_NOT_FOUND) {
        return {
            {"present", false},
            {"reg_status", rc},
            {"raw_dword", nullptr},
            {"status", "default_or_unset"},
        };
    }
    if (rc != ERROR_SUCCESS) {
        return {
            {"present", false},
            {"reg_status", rc},
            {"raw_dword", nullptr},
            {"status", "unavailable"},
        };
    }
    const char* status = "unknown";
    if (value == 2) status = "enabled";
    else if (value == 1) status = "disabled";
    return {
        {"present", true},
        {"reg_status", rc},
        {"raw_dword", value},
        {"status", status},
    };
}

inline nlohmann::json probe_queue_groupings(ID3D12Device* dev) {
    HexenFeatureDataHardwareSchedulingQueueGroupings data{};
    if (!dev) {
        return {
            {"feature_id", 60},
            {"hr", fmt_hr(E_INVALIDARG)},
            {"supported", false},
            {"compute_queues_per_3d_queue", 0},
        };
    }
    const HRESULT hr = dev->CheckFeatureSupport(
        hexen_feature_queue_groupings(), &data, sizeof(data));
    return {
        {"feature_id", 60},
        {"hr", fmt_hr(hr)},
        {"supported", SUCCEEDED(hr)},
        {"compute_queues_per_3d_queue", SUCCEEDED(hr) ? data.ComputeQueuesPer3DQueue : 0u},
    };
}

inline nlohmann::json probe_dynamic_priority(ID3D12Device* dev) {
    nlohmann::json out = {
        {"headers_present", false},
        {"using_minimal_com_declarations", true},
        {"realtime_requested", false},
        {"device9_hr", fmt_hr(E_NOINTERFACE)},
        {"any_elevated_non_realtime_applied", false},
        {"queues", nlohmann::json::array()},
    };
#ifdef D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL
    out["headers_present"] = true;
#endif
    if (!dev) return out;

    Microsoft::WRL::ComPtr<ID3D12Device9> dev9;
    const HRESULT dev9_hr = dev->QueryInterface(IID_PPV_ARGS(&dev9));
    out["device9_hr"] = fmt_hr(dev9_hr);
    if (FAILED(dev9_hr)) return out;

    struct GlobalLevel {
        const char* name;
        D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY value;
    };
    const GlobalLevel kLevels[] = {
        {"IDLE", D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_IDLE},
        {"DEFAULT", D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_DEFAULT},
        {"NORMAL_0", D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_0},
        {"NORMAL_1", D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_1},
        {"NORMAL_7", D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_7},
        {"NORMAL_14", D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_14},
        {"NORMAL_15", D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_NORMAL_15},
    };

    bool any_elevated = false;
    for (auto type : {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE}) {
        const char* type_name = (type == D3D12_COMMAND_LIST_TYPE_DIRECT) ? "DIRECT" : "COMPUTE";
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = type;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qd.Flags = hexen_flag_allow_dynamic_priority();

        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
        const HRESULT dyn_hr =
            dev9->CreateCommandQueue1(&qd, creator_guid(), IID_PPV_ARGS(&queue));
        HRESULT plain_hr = S_OK;
        HRESULT plain_q1_hr = E_NOINTERFACE;
        HRESULT legacy_dyn_hr = E_NOT_SET;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> pq;
        {
            Microsoft::WRL::ComPtr<ID3D12CommandQueue> lq;
            legacy_dyn_hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&lq));
        }
        if (FAILED(dyn_hr)) {
            D3D12_COMMAND_QUEUE_DESC pd = qd;
            pd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
            plain_hr = dev9->CreateCommandQueue1(&pd, creator_guid(), IID_PPV_ARGS(&pq));
            if (SUCCEEDED(plain_hr) && pq) {
                Microsoft::WRL::ComPtr<ID3D12CommandQueue1> pq1;
                plain_q1_hr = pq.As(&pq1);
            }
        }

        Microsoft::WRL::ComPtr<ID3D12CommandQueue1> q1;
        const HRESULT q1_hr = queue ? queue.As(&q1) : E_NOINTERFACE;

        nlohmann::json row = {
            {"type_name", type_name},
            {"type_id", unsigned(type)},
            {"create_dynamic_hr", fmt_hr(dyn_hr)},
            {"create_legacy_dynamic_hr", fmt_hr(legacy_dyn_hr)},
            {"create_plain_hr", fmt_hr(plain_hr)},
            {"plain_queue1_hr", fmt_hr(plain_q1_hr)},
            {"queue1_hr", fmt_hr(q1_hr)},
            {"process_priority", nlohmann::json::object()},
            {"global_priorities", nlohmann::json::array()},
        };

        if (SUCCEEDED(q1_hr) && q1) {
            D3D12_COMMAND_QUEUE_PROCESS_PRIORITY p_init =
                D3D12_COMMAND_QUEUE_PROCESS_PRIORITY_NORMAL;
            const HRESULT p_get0 = q1->GetProcessPriority(&p_init);
            const HRESULT p_set_hi =
                q1->SetProcessPriority(D3D12_COMMAND_QUEUE_PROCESS_PRIORITY_HIGH);
            D3D12_COMMAND_QUEUE_PROCESS_PRIORITY p_after =
                D3D12_COMMAND_QUEUE_PROCESS_PRIORITY_NORMAL;
            const HRESULT p_get1 = q1->GetProcessPriority(&p_after);
            q1->SetProcessPriority(D3D12_COMMAND_QUEUE_PROCESS_PRIORITY_NORMAL);
            row["process_priority"] = {
                {"initial_get_hr", fmt_hr(p_get0)},
                {"initial_value", int(p_init)},
                {"set_high_hr", fmt_hr(p_set_hi)},
                {"applied", p_set_hi == S_OK},
                {"ignored_s_false", p_set_hi == S_FALSE},
                {"readback_hr", fmt_hr(p_get1)},
                {"readback_value", int(p_after)},
            };

            D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY g_init =
                D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_DEFAULT;
            const HRESULT g_get0 = q1->GetGlobalPriority(&g_init);
            row["initial_global_get_hr"] = fmt_hr(g_get0);
            row["initial_global_value"] = int(g_init);

            for (const auto& lvl : kLevels) {
                const HRESULT set_hr = q1->SetGlobalPriority(lvl.value);
                D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY rb =
                    D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_DEFAULT;
                const HRESULT get_hr = q1->GetGlobalPriority(&rb);
                const bool applied = (set_hr == S_OK);
                if (applied && lvl.value > D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_DEFAULT) {
                    any_elevated = true;
                }
                row["global_priorities"].push_back({
                    {"name", lvl.name},
                    {"value", int(lvl.value)},
                    {"hr", fmt_hr(set_hr)},
                    {"applied", applied},
                    {"ignored_s_false", set_hr == S_FALSE},
                    {"readback_hr", fmt_hr(get_hr)},
                    {"readback_value", int(rb)},
                });
            }
            q1->SetGlobalPriority(D3D12_COMMAND_QUEUE_GLOBAL_PRIORITY_DEFAULT);
        }

        out["queues"].push_back(row);
    }
    out["any_elevated_non_realtime_applied"] = any_elevated;
    return out;
}

}  // namespace d3d12_dyn
}  // namespace hexen
