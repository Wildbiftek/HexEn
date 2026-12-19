// Read PID-filtered presentation telemetry from the installed PresentMon service.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define NOMINMAX
#include <windows.h>
#include <PresentMonAPI.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

constexpr auto middleware = L"C:\\Program Files\\Intel\\PresentMonSharedService\\PresentMonAPI2.dll";

template <typename F>
struct Cleanup {
    F release;
    ~Cleanup() { release(); }
};

template <typename F>
Cleanup(F) -> Cleanup<F>;

template <typename T>
T endpoint(HMODULE module, const char* name) {
    auto address = GetProcAddress(module, name);
    if (!address) {
        throw std::runtime_error(std::string("Missing installed PresentMon endpoint ") + name);
    }
    static_assert(sizeof(T) == sizeof(address));
    T function;
    std::memcpy(&function, &address, sizeof(function));
    return function;
}

void check(PM_STATUS status, std::string_view function) {
    if (status != PM_STATUS_SUCCESS) {
        throw std::runtime_error(std::string(function) + " failed with PM_STATUS " + std::to_string(status));
    }
}

struct Metric {
    PM_METRIC id;
    PM_DATA_TYPE type;
    std::optional<PM_UNIT> unit;
    const char* column;
    size_t bytes;
};

constexpr std::array metrics{
    Metric{PM_METRIC_PRESENT_START_QPC, PM_DATA_TYPE_UINT64, PM_UNIT_QPC, "present_start_qpc", sizeof(uint64_t)},
    Metric{PM_METRIC_SWAP_CHAIN_ADDRESS, PM_DATA_TYPE_UINT64, PM_UNIT_DIMENSIONLESS, "swap_chain_index", sizeof(uint64_t)},
    Metric{PM_METRIC_BETWEEN_PRESENTS, PM_DATA_TYPE_DOUBLE, PM_UNIT_MILLISECONDS, "between_presents_ms", sizeof(double)},
    Metric{PM_METRIC_UNTIL_DISPLAYED, PM_DATA_TYPE_DOUBLE, PM_UNIT_MILLISECONDS, "until_displayed_ms", sizeof(double)},
    // The unit describes the aggregate percentage, while the frame value is a bool.
    Metric{PM_METRIC_DROPPED_FRAMES, PM_DATA_TYPE_BOOL, std::nullopt, "dropped", sizeof(bool)},
#ifdef HEXEN_PRESENT_MODE
    Metric{PM_METRIC_PRESENT_MODE, PM_DATA_TYPE_ENUM, std::nullopt, "present_mode", sizeof(PM_PRESENT_MODE)},
    Metric{PM_METRIC_RENDER_PRESENT_LATENCY, PM_DATA_TYPE_DOUBLE, PM_UNIT_MILLISECONDS, "render_present_ms", sizeof(double)},
    Metric{PM_METRIC_IN_PRESENT_API, PM_DATA_TYPE_DOUBLE, PM_UNIT_MILLISECONDS, "in_present_ms", sizeof(double)},
#endif
};

void validate_metrics(const PM_INTROSPECTION_ROOT& root) {
    for (const auto& expected : metrics) {
        const PM_INTROSPECTION_METRIC* found = nullptr;
        for (size_t i = 0; i < root.pMetrics->size; ++i) {
            const auto* metric = static_cast<const PM_INTROSPECTION_METRIC*>(root.pMetrics->pData[i]);
            if (metric->id == expected.id) {
                found = metric;
                break;
            }
        }
        if (!found || !found->pTypeInfo || found->pTypeInfo->frameType != expected.type ||
            (expected.unit && found->unit != *expected.unit)) {
            throw std::runtime_error(std::string("Installed service has incompatible frame metric ") + expected.column);
        }
    }
}

uint32_t positive_number(std::string_view text, uint32_t maximum) {
    uint32_t number = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || number == 0 || number > maximum) {
        throw std::invalid_argument("Expected a positive integer within the requested range");
    }
    return number;
}

template <typename T>
T value(const uint8_t* frame, const PM_QUERY_ELEMENT& element) {
    T result;
    std::memcpy(&result, frame + element.dataOffset, sizeof(T));
    return result;
}

void optional_time(double time) {
    if (std::isfinite(time) && time >= 0) {
        std::cout << time;
    }
}

int capture(HMODULE module, PM_SESSION_HANDLE session, uint32_t pid, uint32_t seconds, uint64_t frequency) {
    const auto start_tracking = endpoint<decltype(&pmStartTrackingProcess)>(module, "pmStartTrackingProcess");
    const auto stop_tracking = endpoint<decltype(&pmStopTrackingProcess)>(module, "pmStopTrackingProcess");
    const auto register_query = endpoint<decltype(&pmRegisterFrameQuery)>(module, "pmRegisterFrameQuery");
    const auto free_query = endpoint<decltype(&pmFreeFrameQuery)>(module, "pmFreeFrameQuery");
    const auto consume = endpoint<decltype(&pmConsumeFrames)>(module, "pmConsumeFrames");

    const HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        throw std::runtime_error("Cannot open target PID for lifetime observation");
    }
    const Cleanup close_process{[&] { CloseHandle(process); }};
    if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
        throw std::runtime_error("Target PID is not running");
    }

    std::array<PM_QUERY_ELEMENT, metrics.size()> query{};
    for (size_t i = 0; i < metrics.size(); ++i) {
        query[i].metric = metrics[i].id;
        query[i].stat = PM_STAT_NONE;
    }
    PM_FRAME_QUERY_HANDLE handle = nullptr;
    uint32_t stride = 0;
    check(register_query(session, &handle, query.data(), query.size(), &stride), "pmRegisterFrameQuery");
    const Cleanup release_query{[&] { free_query(handle); }};
    if (stride == 0 || stride > 4096) {
        throw std::runtime_error("Installed service returned an invalid frame record size");
    }
    for (size_t i = 0; i < query.size(); ++i) {
        if (query[i].dataSize != metrics[i].bytes || query[i].dataOffset >= stride ||
            query[i].dataSize > stride - query[i].dataOffset) {
            throw std::runtime_error(std::string("Invalid frame buffer layout for ") + metrics[i].column);
        }
    }

    check(start_tracking(session, pid), "pmStartTrackingProcess");
    const Cleanup stop{[&] { stop_tracking(session, pid); }};
    constexpr uint32_t batch_size = 128;
    const auto record_limit = std::max<size_t>(65536, size_t(seconds) * 1024);
    const HANDLE parent = GetStdHandle(STD_INPUT_HANDLE);
    const bool piped = GetFileType(parent) == FILE_TYPE_PIPE;
    std::vector<uint8_t> rows(static_cast<size_t>(stride) * batch_size);
    std::unordered_map<uint64_t, size_t> chains;
    size_t total = 0;
    std::cout << "pid,qpc_frequency,present_start_qpc,swap_chain_index,between_presents_ms,until_displayed_ms,dropped"
#ifdef HEXEN_PRESENT_MODE
              << ",present_mode,render_present_ms,in_present_ms"
#endif
              << '\n'
              << std::setprecision(17);
    using clock = std::chrono::steady_clock;
    auto end = clock::now() + std::chrono::seconds(seconds);
    bool draining = false;
    uint64_t stop_tick = 0;
    while (clock::now() < end) {
        if (piped && !draining && !PeekNamedPipe(parent, nullptr, 0, nullptr, nullptr, nullptr)) {
            // The service can deliver a batch >1 s late. Drain until we see a
            // present past shutdown, bounded even if the target stops drawing.
            draining = true;
            LARGE_INTEGER now{};
            if (QueryPerformanceCounter(&now)) stop_tick = now.QuadPart;
            end = std::min(end, clock::now() + std::chrono::seconds(4));
        }
        if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
            break;
        }
        auto count = batch_size;
        check(consume(handle, pid, rows.data(), &count), "pmConsumeFrames");
        if (count > batch_size || total + count > record_limit) {
            throw std::runtime_error("Bounded frame count exceeded");
        }
        bool caught_up = false;
        for (uint32_t i = 0; i < count; ++i) {
            const auto* row = rows.data() + static_cast<size_t>(i) * stride;
            const auto ticks = value<uint64_t>(row, query[0]);
            if (stop_tick && ticks >= stop_tick) caught_up = true;
            const auto raw_chain = value<uint64_t>(row, query[1]);
            const auto chain = chains.try_emplace(raw_chain, chains.size() + 1).first->second;
            const auto dropped = value<bool>(row, query[4]);
            std::cout << pid << ',' << frequency << ',' << ticks << ',' << chain << ',';
            optional_time(value<double>(row, query[2]));
            std::cout << ',';
            if (!dropped) {
                optional_time(value<double>(row, query[3]));
            }
            std::cout << ',' << static_cast<int>(dropped);
#ifdef HEXEN_PRESENT_MODE
            std::cout << ',' << int(value<PM_PRESENT_MODE>(row, query[5])) << ',';
            optional_time(value<double>(row, query[6]));
            std::cout << ',';
            optional_time(value<double>(row, query[7]));
#endif
            std::cout << '\n';
        }
        total += count;
        if (caught_up) break;
        if (count < batch_size && WaitForSingleObject(process, 10) != WAIT_TIMEOUT) {
            break;
        }
    }
    std::cout.flush();
    if (!std::cout) {
        throw std::runtime_error("Could not write presentation CSV");
    }
    std::cerr << "Received " << total << " presentation records.\n";
    return total ? 0 : 3;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const bool metadata = argc == 2 && std::string_view(argv[1]) == "--metadata";
        const bool track = argc == 5 && std::string_view(argv[1]) == "--pid" && std::string_view(argv[3]) == "--seconds";
        if (!metadata && !track) {
            std::cerr << "Usage: presentmon_service_client --metadata | --pid PID --seconds 1..3660\n";
            return 2;
        }
        const auto pid = track ? positive_number(argv[2], UINT32_MAX) : 0;
        const auto seconds = track ? positive_number(argv[4], 3660) : 0;
        const auto module = LoadLibraryExW(middleware, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) {
            throw std::runtime_error("Could not load installed PresentMon middleware. Win32 " + std::to_string(GetLastError()));
        }
        const Cleanup free_module{[&] { FreeLibrary(module); }};
        const auto version_fn = endpoint<decltype(&pmGetApiVersion)>(module, "pmGetApiVersion");
        const auto open = endpoint<decltype(&pmOpenSession)>(module, "pmOpenSession");
        const auto close = endpoint<decltype(&pmCloseSession)>(module, "pmCloseSession");
        const auto get_root = endpoint<decltype(&pmGetIntrospectionRoot)>(module, "pmGetIntrospectionRoot");
        const auto free_root = endpoint<decltype(&pmFreeIntrospectionRoot)>(module, "pmFreeIntrospectionRoot");

        PM_VERSION version{};
        check(version_fn(&version), "pmGetApiVersion");
        LARGE_INTEGER frequency{};
        if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) {
            throw std::runtime_error("Could not read QPC frequency");
        }
        PM_SESSION_HANDLE session = nullptr;
        check(open(&session), "pmOpenSession");
        const Cleanup close_session{[&] { close(session); }};
        const PM_INTROSPECTION_ROOT* root = nullptr;
        check(get_root(session, &root), "pmGetIntrospectionRoot");
        const Cleanup release_root{[&] { free_root(root); }};
        if (!root || !root->pMetrics) {
            throw std::runtime_error("Installed service returned no metric metadata");
        }
        validate_metrics(*root);
        if (metadata) {
            std::cout << "{\"api_version\":\"" << version.major << '.' << version.minor << '.' << version.patch
                      << "\",\"qpc_frequency\":" << frequency.QuadPart << ",\"tracking\":false,\"metrics\":[";
            for (size_t i = 0; i < metrics.size(); ++i) {
                if (i != 0) std::cout << ',';
                std::cout << '"' << metrics[i].column << '"';
            }
            std::cout << "]}\n";
            return 0;
        }
        return capture(module, session, pid, seconds, static_cast<uint64_t>(frequency.QuadPart));
    } catch (const std::exception& error) {
        std::cerr << "PresentMon service client: " << error.what() << '\n';
        return 1;
    }
}
