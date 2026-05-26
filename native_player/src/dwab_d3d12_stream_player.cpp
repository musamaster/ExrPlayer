#include "dwab_stream_protocol.h"
#include "dwab_stream_sizing.h"

#include <windows.h>
#include <avrt.h>
#include <mmsystem.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <atomic>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef EXR_PLAYER_HAS_OCIO
#define EXR_PLAYER_HAS_OCIO 0
#endif

#if EXR_PLAYER_HAS_OCIO
#include <OpenColorIO/OpenColorIO.h>
#endif

using Microsoft::WRL::ComPtr;

namespace
{
constexpr uint32_t kMaxBackBufferCount = 8;
constexpr uint32_t kDefaultBackBufferCount = 8;
constexpr UINT kDefaultSwapchainFrameLatency = 2;
constexpr UINT kSwapchainFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
constexpr int kDebugOverlayWidth = 470;
constexpr int kDebugOverlayHeight = 164;
constexpr int kDebugOverlayPadding = 14;
constexpr uint32_t kDebugOverlayTextureWidth = 512;
constexpr uint32_t kDebugOverlayTextureHeight = 224;

enum class DisplayTransform
{
    Linear = 0,
    OcioAces13Srgb = 1
};

struct Options
{
    std::filesystem::path folder = L"E:\\ExrPlayer\\TestFootage\\Front";
    std::wstring stream_leaf = L"Front";
    int fps = 60;
    bool launch_sidecar = true;
    std::wstring texture_format = L"bc6u";
    int bc6_quality = 1;
    std::filesystem::path present_log_path;
    uint64_t run_frames = 0;
    int warmup_ms = -1;
    bool update_title = false;
    UINT sync_interval = 1;
    bool software_pace = true;
    bool software_pace_explicit = false;
    int submit_lead_ms = 4;
    bool wait_frame_latency = false;
    bool wait_frame_latency_explicit = false;
    bool cache_only = false;
    bool fullscreen = false;
    bool exclusive = false;
    uint32_t backbuffer_count = kDefaultBackBufferCount;
    UINT frame_latency = kDefaultSwapchainFrameLatency;
    UINT present_duration = 1;
    std::filesystem::path sidecar_trace_log_path;
    int prepare_workers = 4;
    int prepare_slots = 128;
    int prepare_ahead = 0;
    int active_window = 0;
    int chunk_threads = 12;
    int producer_runway = -1;
    int producer_upload_interval = 1;
    int vram_budget_percent = 90;
    bool hybrid_cache = true;
    int ram_cache_window = 0;
    int ram_cache_budget_percent = 50;
    bool disk_bc6_cache = false;
    bool direct_storage_dds = false;
    std::filesystem::path disk_bc6_cache_dir;
    bool dxgi_stats = false;
    bool debug_overlay = false;
    DisplayTransform display_transform = DisplayTransform::OcioAces13Srgb;
};

struct SharedView
{
    HANDLE mapping = nullptr;
    dwab_stream::SharedState* shared = nullptr;

    ~SharedView()
    {
        if (shared)
            UnmapViewOfFile(shared);
        if (mapping)
            CloseHandle(mapping);
    }
};

struct ProcessHandle
{
    HANDLE process = nullptr;

    ~ProcessHandle()
    {
        if (process)
            CloseHandle(process);
    }
};

struct VideoMemoryStats
{
    bool valid = false;
    uint64_t usage_mib = 0;
    uint64_t budget_mib = 0;
    uint64_t available_mib = 0;
};

std::wstring HresultMessage(const wchar_t* stage, HRESULT hr)
{
    std::wstringstream ss;
    ss << stage << L" failed hr=0x" << std::hex << static_cast<unsigned long>(hr);
    return ss.str();
}

std::wstring Quote(const std::wstring& text)
{
    return L"\"" + text + L"\"";
}

std::filesystem::path ExeDirectory()
{
    std::wstring path(MAX_PATH, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    while (length == path.size())
    {
        path.resize(path.size() * 2, L'\0');
        length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    }
    path.resize(length);
    return std::filesystem::path(path).parent_path();
}

void ApplyDirectStorageDdsSizing(Options& options)
{
    if (!options.direct_storage_dds)
        return;

    constexpr int dds_window = dwab_stream_sizing::kDirectStorageDdsActiveWindowFrames;
    if (options.active_window <= 0 || options.active_window > dds_window)
        options.active_window = dds_window;

    const int dds_prepare_ahead = std::min<int>(
        static_cast<int>(dwab_stream::kMaxSlots) - static_cast<int>(dwab_stream_sizing::kRingGuardSlots),
        options.active_window + dwab_stream_sizing::kDirectStorageDdsPrepareLeadFrames);
    if (options.prepare_ahead <= 0 || options.prepare_ahead > dds_prepare_ahead)
        options.prepare_ahead = dds_prepare_ahead;

    if (options.producer_runway < 0 || options.producer_runway > dwab_stream_sizing::kDirectStorageDdsProducerRunwayFrames)
        options.producer_runway = dwab_stream_sizing::kDirectStorageDdsProducerRunwayFrames;

    // Native DDS is already final BC6U data; RAM/disk BC6 caches just add
    // bookkeeping and startup wait without helping the DirectStorage path.
    options.hybrid_cache = false;
    options.ram_cache_window = 0;
    options.disk_bc6_cache = false;
    options.disk_bc6_cache_dir.clear();
    if (!options.software_pace_explicit)
        options.software_pace = false;
    if (!options.wait_frame_latency_explicit)
        options.wait_frame_latency = true;
}

std::wstring NormalizeStreamName(const std::wstring& raw)
{
    if (raw.find(L'\\') != std::wstring::npos)
        return raw;
    return L"Local\\DwabStreamD3D12_v2_" + raw;
}

std::wstring SafeStreamLeaf(std::wstring text)
{
    for (wchar_t& ch : text)
    {
        if (!std::iswalnum(ch))
            ch = L'_';
    }
    return text.empty() ? L"default" : text;
}

std::wstring LowerCopy(std::wstring text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return text;
}

bool ParseDisplayTransform(const std::wstring& raw, DisplayTransform& out_transform)
{
    const std::wstring value = LowerCopy(raw);
    if (value == L"linear" || value == L"none" || value == L"off" || value == L"raw")
    {
        out_transform = DisplayTransform::Linear;
        return true;
    }
    if (value == L"ocio13-srgb" || value == L"ocio-aces13-srgb" ||
        value == L"aces13-srgb" || value == L"aces1.3-srgb" ||
        value == L"aces-1.3-srgb" || value == L"srgb" ||
        value == L"ocio13-rec709" || value == L"ocio-aces13-rec709" ||
        value == L"aces13-rec709" || value == L"aces1.3-rec709" ||
        value == L"aces-1.3-rec709" || value == L"rec709")
    {
        out_transform = DisplayTransform::OcioAces13Srgb;
        return true;
    }
    return false;
}

const wchar_t* DisplayTransformName(DisplayTransform transform)
{
    switch (transform)
    {
    case DisplayTransform::OcioAces13Srgb:
        return L"OCIO ACES 1.3 sRGB";
    case DisplayTransform::Linear:
    default:
        return L"Linear";
    }
}

std::wstring MakeUniqueLaunchStreamName(const std::wstring& leaf)
{
    std::wstring safe_leaf = SafeStreamLeaf(leaf);
    if (safe_leaf.size() > 8)
        safe_leaf.resize(8);

    // Keep this deliberately short: shared texture names are copied through a
    // fixed-size protocol buffer, so long session names can truncate slot names.
    return L"Local\\DWAB_" +
        safe_leaf +
        L"_" + std::to_wstring(GetCurrentProcessId()) +
        L"_" + std::to_wstring(GetTickCount64() & 0xffffffull);
}

std::wstring MakePresentFenceName()
{
    return L"Local\\DWABF_" +
        std::to_wstring(GetCurrentProcessId()) +
        L"_" + std::to_wstring(GetTickCount64() & 0xffffffull);
}

void CopyWideTruncated(wchar_t* dst, size_t capacity, const std::wstring& src)
{
    if (!dst || capacity == 0)
        return;
    const size_t count = std::min(capacity - 1, src.size());
    std::wmemcpy(dst, src.c_str(), count);
    dst[count] = L'\0';
}

D3D12_RESOURCE_BARRIER Transition(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

int WrapFrame(int frame, int total)
{
    if (total <= 0)
        return 0;
    const int wrapped = frame % total;
    return wrapped < 0 ? wrapped + total : wrapped;
}

bool ParseOptions(int argc, wchar_t** argv, Options& options)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--attach")
        {
            options.launch_sidecar = false;
        }
        else if (arg == L"--folder" && i + 1 < argc)
        {
            options.folder = argv[++i];
            options.stream_leaf = options.folder.filename().wstring();
        }
        else if (arg == L"--stream" && i + 1 < argc)
        {
            options.stream_leaf = argv[++i];
        }
        else if (arg == L"--fps" && i + 1 < argc)
        {
            options.fps = std::max(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--bc6u")
        {
            options.texture_format = L"bc6u";
            options.bc6_quality = 1;
        }
        else if (arg == L"--bc6u-fast")
        {
            options.texture_format = L"bc6u";
            options.bc6_quality = 0;
        }
        else if (arg == L"--bc6u-normal" || arg == L"--bc6u-high")
        {
            options.texture_format = L"bc6u";
            options.bc6_quality = 1;
        }
        else if ((arg == L"--bc6u-quality" || arg == L"--bc6-quality") && i + 1 < argc)
        {
            options.texture_format = L"bc6u";
            std::wstring value = argv[++i];
            std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            options.bc6_quality = (value == L"fast" || value == L"0") ? 0 : 1;
        }
        else if (arg == L"--rgba16f")
        {
            options.texture_format = L"rgba16f";
        }
        else if ((arg == L"--format" || arg == L"--texture-format") && i + 1 < argc)
        {
            options.texture_format = argv[++i];
        }
        else if ((arg == L"--display-transform" || arg == L"--view-transform" || arg == L"--ocio") && i + 1 < argc)
        {
            if (!ParseDisplayTransform(argv[++i], options.display_transform))
            {
                std::wcerr << L"Unknown display transform. Use linear or ocio13-srgb.\n";
                return false;
            }
        }
        else if (arg == L"--ocio13-srgb" || arg == L"--aces13-srgb" ||
                 arg == L"--ocio13-rec709" || arg == L"--aces13-rec709")
        {
            options.display_transform = DisplayTransform::OcioAces13Srgb;
        }
        else if (arg == L"--linear-display" || arg == L"--no-display-transform")
        {
            options.display_transform = DisplayTransform::Linear;
        }
        else if (arg == L"--present-log" && i + 1 < argc)
        {
            options.present_log_path = argv[++i];
        }
        else if ((arg == L"--sidecar-trace-log" || arg == L"--trace-log") && i + 1 < argc)
        {
            options.sidecar_trace_log_path = argv[++i];
        }
        else if (arg == L"--prepare-workers" && i + 1 < argc)
        {
            options.prepare_workers = std::clamp(_wtoi(argv[++i]), 1, 96);
        }
        else if (arg == L"--prepare-slots" && i + 1 < argc)
        {
            options.prepare_slots = std::clamp(_wtoi(argv[++i]), 8, 512);
        }
        else if (arg == L"--prepare-ahead" && i + 1 < argc)
        {
            options.prepare_ahead = std::clamp(_wtoi(argv[++i]), 0, 4096);
        }
        else if (arg == L"--active-window" && i + 1 < argc)
        {
            options.active_window = std::clamp(_wtoi(argv[++i]), 0, static_cast<int>(dwab_stream::kMaxSlots) - 4);
        }
        else if (arg == L"--producer-runway" && i + 1 < argc)
        {
            options.producer_runway = std::clamp(_wtoi(argv[++i]), 0, static_cast<int>(dwab_stream::kMaxSlots) - 1);
        }
        else if ((arg == L"--producer-upload-interval" || arg == L"--upload-every-frames") && i + 1 < argc)
        {
            options.producer_upload_interval = std::clamp(_wtoi(argv[++i]), 1, 16);
        }
        else if (arg == L"--chunk-threads" && i + 1 < argc)
        {
            options.chunk_threads = std::clamp(_wtoi(argv[++i]), 1, 128);
        }
        else if ((arg == L"--vram-budget-percent" || arg == L"--resident-budget-percent") && i + 1 < argc)
        {
            options.vram_budget_percent = std::clamp(_wtoi(argv[++i]), 1, 100);
        }
        else if ((arg == L"--ram-cache-window" || arg == L"--system-ram-cache-window") && i + 1 < argc)
        {
            options.ram_cache_window = std::clamp(_wtoi(argv[++i]), 0, 32768);
        }
        else if ((arg == L"--ram-cache-budget-percent" || arg == L"--system-ram-budget-percent") && i + 1 < argc)
        {
            options.ram_cache_budget_percent = std::clamp(_wtoi(argv[++i]), 1, 100);
        }
        else if (arg == L"--no-hybrid-cache")
        {
            options.hybrid_cache = false;
        }
        else if (arg == L"--hybrid-cache")
        {
            options.hybrid_cache = true;
        }
        else if (arg == L"--disk-bc6-cache")
        {
            options.disk_bc6_cache = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-')
                options.disk_bc6_cache_dir = argv[++i];
        }
        else if ((arg == L"--disk-bc6-cache-dir" || arg == L"--bc6-cache-dir") && i + 1 < argc)
        {
            options.disk_bc6_cache = true;
            options.disk_bc6_cache_dir = argv[++i];
        }
        else if (arg == L"--no-disk-bc6-cache")
        {
            options.disk_bc6_cache = false;
            options.disk_bc6_cache_dir.clear();
        }
        else if (arg == L"--direct-storage-dds" || arg == L"--dstorage-dds")
        {
            options.direct_storage_dds = true;
        }
        else if (arg == L"--no-direct-storage-dds" || arg == L"--no-dstorage-dds")
        {
            options.direct_storage_dds = false;
        }
        else if (arg == L"--run-frames" && i + 1 < argc)
        {
            options.run_frames = std::max<int>(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--warmup-ms" && i + 1 < argc)
        {
            options.warmup_ms = std::max<int>(-1, _wtoi(argv[++i]));
        }
        else if (arg == L"--no-title")
        {
            options.update_title = false;
        }
        else if (arg == L"--title")
        {
            options.update_title = true;
        }
        else if (arg == L"--present0")
        {
            options.sync_interval = 0;
        }
        else if (arg == L"--no-software-pace")
        {
            options.software_pace = false;
            options.software_pace_explicit = true;
        }
        else if (arg == L"--software-pace")
        {
            options.software_pace = true;
            options.software_pace_explicit = true;
        }
        else if (arg == L"--submit-lead-ms" && i + 1 < argc)
        {
            options.submit_lead_ms = std::clamp(_wtoi(argv[++i]), 0, 12);
        }
        else if (arg == L"--wait-frame-latency")
        {
            options.wait_frame_latency = true;
            options.wait_frame_latency_explicit = true;
        }
        else if (arg == L"--no-wait-frame-latency")
        {
            options.wait_frame_latency = false;
            options.wait_frame_latency_explicit = true;
        }
        else if (arg == L"--cache-only")
        {
            options.cache_only = true;
        }
        else if (arg == L"--dxgi-stats")
        {
            options.dxgi_stats = true;
        }
        else if (arg == L"--debug-overlay")
        {
            options.debug_overlay = true;
        }
        else if (arg == L"--fullscreen")
        {
            options.fullscreen = true;
        }
        else if (arg == L"--exclusive")
        {
            options.fullscreen = true;
            options.exclusive = true;
        }
        else if (arg == L"--backbuffers" && i + 1 < argc)
        {
            options.backbuffer_count = static_cast<uint32_t>(std::clamp(_wtoi(argv[++i]), 2, static_cast<int>(kMaxBackBufferCount)));
        }
        else if (arg == L"--frame-latency" && i + 1 < argc)
        {
            options.frame_latency = static_cast<UINT>(std::clamp(_wtoi(argv[++i]), 1, static_cast<int>(kMaxBackBufferCount)));
        }
        else if (arg == L"--present-duration" && i + 1 < argc)
        {
            options.present_duration = static_cast<UINT>(std::clamp(_wtoi(argv[++i]), 0, 4));
        }
        else if (arg == L"--help" || arg == L"-h")
        {
            std::wcout
                << L"Usage: dwab_d3d12_stream_player [--folder path] [--stream Front] [--attach] [--fps 60] [--format bc6u|rgba16f] [--bc6u-quality fast|normal] [--display-transform linear|ocio13-srgb] [--present-log path] [--sidecar-trace-log path] [--prepare-workers N] [--chunk-threads N] [--run-frames N] [--warmup-ms N|-1 auto] [--active-window N|0 auto] [--prepare-ahead N|0 auto] [--vram-budget-percent N] [--ram-cache-window N] [--ram-cache-budget-percent N] [--disk-bc6-cache [dir]] [--direct-storage-dds] [--no-title] [--present0] [--software-pace] [--submit-lead-ms N] [--wait-frame-latency|--no-wait-frame-latency] [--cache-only] [--dxgi-stats] [--debug-overlay] [--fullscreen] [--exclusive] [--backbuffers N] [--frame-latency N] [--present-duration N] [--producer-runway N] [--producer-upload-interval N]\n"
                << L"Keys: Space play/pause, D debug overlay, R rotate canvas, Left/Right step, Esc quit.\n";
            return false;
        }
        else if (arg.size() > 2 && arg[0] == L'-' && arg[1] == L'-')
        {
            std::wcerr << L"Unknown option: " << arg << L"\n";
            return false;
        }
        else
        {
            options.folder = arg;
            options.stream_leaf = options.folder.filename().wstring();
        }
    }
    if (options.stream_leaf.empty())
        options.stream_leaf = L"Front";
    return true;
}

bool LaunchSidecar(const Options& options, const std::wstring& stream_name, ProcessHandle& out_process, std::wstring& error)
{
    const std::filesystem::path sidecar = ExeDirectory() / L"dwab_d3d12_streamer.exe";
    std::wstring command = Quote(sidecar.wstring()) + L" " + Quote(options.folder.wstring()) +
        L" --serve --format " + Quote(options.texture_format) +
        L" --stream-name " + Quote(stream_name) +
        L" --prepare-workers " + std::to_wstring(options.prepare_workers) +
        L" --prepare-slots " + std::to_wstring(options.prepare_slots) +
        L" --prepare-ahead " + std::to_wstring(options.prepare_ahead) +
        L" --active-window " + std::to_wstring(options.active_window) +
        L" --chunk-threads " + std::to_wstring(options.chunk_threads) +
        L" --vram-budget-percent " + std::to_wstring(options.vram_budget_percent) +
        L" --ram-cache-window " + std::to_wstring(options.ram_cache_window) +
        L" --ram-cache-budget-percent " + std::to_wstring(options.ram_cache_budget_percent);
    command += options.hybrid_cache ? L" --hybrid-cache" : L" --no-hybrid-cache";
    if (options.texture_format == L"bc6u")
        command += (std::clamp(options.bc6_quality, 0, 1) == 0) ? L" --bc6u-fast" : L" --bc6u-normal";
    if (options.disk_bc6_cache)
    {
        command += L" --disk-bc6-cache";
        if (!options.disk_bc6_cache_dir.empty())
            command += L" " + Quote(options.disk_bc6_cache_dir.wstring());
    }
    if (options.direct_storage_dds)
        command += L" --direct-storage-dds";
    if (!options.sidecar_trace_log_path.empty())
        command += L" --trace-log " + Quote(options.sidecar_trace_log_path.wstring());

    STARTUPINFOW startup {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process {};
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    if (!CreateProcessW(
            nullptr,
            mutable_command.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
            nullptr,
            nullptr,
            &startup,
            &process))
    {
        error = L"CreateProcessW sidecar failed error=" + std::to_wstring(GetLastError());
        return false;
    }
    CloseHandle(process.hThread);
    out_process.process = process.hProcess;
    return true;
}

bool OpenSharedStream(const std::wstring& stream_name, int timeout_ms, SharedView& out_view, std::wstring& error)
{
    const auto started = std::chrono::steady_clock::now();
    while (true)
    {
        HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, stream_name.c_str());
        if (mapping)
        {
            auto* shared = static_cast<dwab_stream::SharedState*>(
                MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(dwab_stream::SharedState)));
            if (!shared)
            {
                CloseHandle(mapping);
                error = L"MapViewOfFile failed error=" + std::to_wstring(GetLastError());
                return false;
            }
            const bool header_ready =
                shared->magic == dwab_stream::kMagic &&
                shared->version == dwab_stream::kVersion &&
                shared->byte_size == sizeof(dwab_stream::SharedState) &&
                shared->slot_struct_size == sizeof(dwab_stream::SlotState) &&
                shared->width > 0 &&
                shared->height > 0 &&
                shared->frame_count > 0 &&
                shared->slot_count > 0;
            if (!header_ready)
            {
                const bool looks_uninitialized =
                    (shared->magic == 0 && shared->version == 0) ||
                    shared->byte_size == 0 ||
                    (shared->magic == dwab_stream::kMagic &&
                     shared->version == dwab_stream::kVersion &&
                     (shared->width == 0 || shared->height == 0 || shared->frame_count == 0 || shared->slot_count == 0));
                UnmapViewOfFile(shared);
                CloseHandle(mapping);
                if (looks_uninitialized &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - started).count() <= timeout_ms)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }
                error = L"DWAB stream protocol mismatch.";
                return false;
            }
            out_view.mapping = mapping;
            out_view.shared = shared;
            return true;
        }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count() > timeout_ms)
        {
            error = L"Timed out opening stream mapping " + stream_name;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

bool ReadStableSnapshot(const dwab_stream::SharedState* shared, dwab_stream::SharedState& out, int timeout_ms)
{
    const auto started = std::chrono::steady_clock::now();
    while (true)
    {
        const uint64_t before = shared->present_serial;
        if ((before & 1ull) == 0)
        {
            out = *shared;
            MemoryBarrier();
            const uint64_t after = shared->present_serial;
            if (before == after && (after & 1ull) == 0)
                return true;
        }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count() > timeout_ms)
        {
            return false;
        }
        Sleep(0);
    }
}

uint32_t VisibleWidth(const dwab_stream::SharedState& shared)
{
    return shared.display_width > 0 ? shared.display_width : shared.width;
}

uint32_t VisibleHeight(const dwab_stream::SharedState& shared)
{
    return shared.display_height > 0 ? shared.display_height : shared.height;
}

void RequestFrame(dwab_stream::SharedState& shared, int frame)
{
    if (shared.requested_frame != frame)
    {
        shared.requested_frame = frame;
        MemoryBarrier();
        ++shared.request_serial;
        MemoryBarrier();
    }
}

void PermitProducerUploads(dwab_stream::SharedState& shared, uint32_t count = 1, uint32_t max_outstanding = 16)
{
    if (count == 0)
        return;
    max_outstanding = std::max<uint32_t>(1, max_outstanding);
    const uint64_t outstanding = shared.upload_permit_serial - shared.upload_consumed_serial;
    if (outstanding < max_outstanding)
    {
        const uint32_t grant = std::min<uint32_t>(
            count,
            max_outstanding - static_cast<uint32_t>(outstanding));
        shared.upload_permit_serial += grant;
    }
    MemoryBarrier();
}

void SetProducerPaused(dwab_stream::SharedState& shared, bool paused)
{
    const uint32_t old_flags = shared.request_flags;
    const uint32_t new_flags = paused
        ? (old_flags | dwab_stream::kRequestFlagProducerPaused)
        : (old_flags & ~dwab_stream::kRequestFlagProducerPaused);
    if (new_flags == old_flags)
        return;
    shared.request_flags = new_flags;
    MemoryBarrier();
}

int FindReadySlot(const dwab_stream::SharedState& shared, int frame)
{
    const uint32_t slot_count = std::min<uint32_t>(shared.slot_count, dwab_stream::kMaxSlots);
    for (uint32_t i = 0; i < slot_count; ++i)
    {
        const auto& slot = shared.slots[i];
        if (slot.ready && slot.frame_index == frame && slot.shared_texture_name[0])
            return static_cast<int>(i);
    }
    return -1;
}

int CountContiguousReady(const dwab_stream::SharedState& shared, int start_frame, int max_count)
{
    const int total = std::max<int>(1, static_cast<int>(shared.frame_count));
    int count = 0;
    for (; count < max_count; ++count)
    {
        const int frame = WrapFrame(start_frame + count, total);
        if (FindReadySlot(shared, frame) < 0)
            break;
    }
    return count;
}

using PlayerClock = std::chrono::steady_clock;

PlayerClock::duration PlaybackFrameDuration(int fps)
{
    return std::chrono::duration_cast<PlayerClock::duration>(
        std::chrono::duration<double>(1.0 / static_cast<double>(std::max(1, fps))));
}

void WaitForPlaybackDeadline(PlayerClock::time_point deadline)
{
    constexpr DWORD kCreateWaitableTimerHighResolution = 0x00000002;
    static HANDLE high_precision_timer = []() -> HANDLE {
        HANDLE timer = CreateWaitableTimerExW(
            nullptr,
            nullptr,
            kCreateWaitableTimerHighResolution,
            TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!timer)
            timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        return timer;
    }();

    for (;;)
    {
        const auto now = PlayerClock::now();
        if (now >= deadline)
            return;

        const auto remaining = deadline - now;
        if (remaining > std::chrono::milliseconds(2) && high_precision_timer)
        {
            const auto wait_duration = remaining - std::chrono::milliseconds(1);
            const auto wait_100ns =
                std::max<int64_t>(
                    1,
                    std::chrono::duration_cast<std::chrono::nanoseconds>(wait_duration).count() / 100);
            LARGE_INTEGER due_time {};
            due_time.QuadPart = -wait_100ns;
            if (SetWaitableTimer(high_precision_timer, &due_time, 0, nullptr, nullptr, FALSE))
                WaitForSingleObject(high_precision_timer, INFINITE);
            else
                Sleep(1);
        }
        else
        {
            // Yielding in the final timing window is a common source of one-frame
            // hiccups under desktop GPU load, so spin briefly for presentation.
            YieldProcessor();
        }
    }
}

int AdaptiveWarmupTarget(
    const dwab_stream::SharedState& shared,
    int playback_fps)
{
    const int total = std::max<int>(1, static_cast<int>(shared.frame_count));
    const int active_window = std::max<int>(
        1,
        std::min<int>(
            total,
            std::max<int>(1, static_cast<int>(shared.active_window))));
    const dwab_stream::TextureFormat format =
        shared.texture_format == static_cast<uint32_t>(dwab_stream::TextureFormat::Rgba16Float)
            ? dwab_stream::TextureFormat::Rgba16Float
            : dwab_stream::TextureFormat::Bc6u;
    return dwab_stream_sizing::MakePlaybackSizing(
        total,
        static_cast<int>(shared.width),
        static_cast<int>(shared.height),
        format,
        playback_fps,
        active_window).warmup_frames;
}

int AutoProducerRunway(const dwab_stream::SharedState& shared, int playback_fps)
{
    const int total = std::max<int>(1, static_cast<int>(shared.frame_count));
    const int active_window = std::max<int>(
        1,
        std::min<int>(
            total,
            std::max<int>(1, static_cast<int>(shared.active_window))));
    const dwab_stream::TextureFormat format =
        shared.texture_format == static_cast<uint32_t>(dwab_stream::TextureFormat::Rgba16Float)
            ? dwab_stream::TextureFormat::Rgba16Float
            : dwab_stream::TextureFormat::Bc6u;
    return dwab_stream_sizing::MakePlaybackSizing(
        total,
        static_cast<int>(shared.width),
        static_cast<int>(shared.height),
        format,
        playback_fps,
        active_window).producer_runway_frames;
}

int AutoWarmupTimeoutMs(const dwab_stream::SharedState& shared, int warmup_target, int playback_fps)
{
    const dwab_stream::TextureFormat format =
        shared.texture_format == static_cast<uint32_t>(dwab_stream::TextureFormat::Rgba16Float)
            ? dwab_stream::TextureFormat::Rgba16Float
            : dwab_stream::TextureFormat::Bc6u;
    const double process_ms = dwab_stream_sizing::EstimateProcessMs(
        static_cast<int>(shared.width),
        static_cast<int>(shared.height),
        format);
    const double target_ms = 1000.0 / static_cast<double>(std::max(1, playback_fps));
    const double expected_ms = static_cast<double>(std::max(1, warmup_target)) * std::max(process_ms, target_ms);
    return std::clamp(static_cast<int>(std::ceil(expected_ms * 1.75)), 8000, 90000);
}

const wchar_t* TextureFormatName(uint32_t format)
{
    return format == static_cast<uint32_t>(dwab_stream::TextureFormat::Bc6u) ? L"bc6u" :
        format == static_cast<uint32_t>(dwab_stream::TextureFormat::Rgba16Float) ? L"rgba16f" : L"unknown";
}

struct RenderBreakdown
{
    double bind_ms = 0.0;
    double wait_frame_ms = 0.0;
    double encode_ms = 0.0;
    double execute_ms = 0.0;
    double present_ms = 0.0;
    double signal_ms = 0.0;
    uint64_t signal_value = 0;
    uint32_t media_stats_valid = 0;
    uint32_t media_present_count = 0;
    uint32_t media_present_refresh_count = 0;
    uint32_t media_sync_refresh_count = 0;
    uint32_t media_approved_duration = 0;
    uint32_t media_composition_mode = 0;
};

std::wstring WidenAscii(const std::string& text)
{
    return std::wstring(text.begin(), text.end());
}

bool BuildOcioAces13SrgbPixelShader(std::string& out_shader, std::wstring& error)
{
#if EXR_PLAYER_HAS_OCIO
    try
    {
        namespace OCIO = OCIO_NAMESPACE;

        const OCIO::ConstConfigRcPtr config =
            OCIO::Config::CreateFromBuiltinConfig("cg-config-v2.2.0_aces-v1.3_ocio-v2.4");
        const OCIO::ConstProcessorRcPtr processor =
            config->getProcessor("ACEScg", "sRGB - Display", "ACES 1.0 - SDR Video", OCIO::TRANSFORM_DIR_FORWARD);
        const OCIO::ConstGPUProcessorRcPtr gpu_processor =
            processor->getOptimizedGPUProcessor(OCIO::OPTIMIZATION_DEFAULT);

        OCIO::GpuShaderDescRcPtr shader_desc = OCIO::GpuShaderDesc::CreateShaderDesc();
        shader_desc->setLanguage(OCIO::GPU_LANGUAGE_HLSL_SM_5_0);
        shader_desc->setFunctionName("OCIOConvert");
        shader_desc->setResourcePrefix("Ocio");
        shader_desc->setAllowTexture1D(false);
        gpu_processor->extractGpuShaderInfo(shader_desc);

        // This ACES 1.3 display-view compiles to pure HLSL on OCIO 2.4/2.5.
        // If a future config emits LUT resources, fail loudly rather than
        // silently falling back to a wrong approximation.
        if (shader_desc->getNumTextures() != 0 || shader_desc->getNum3DTextures() != 0)
        {
            std::wstringstream ss;
            ss << L"OCIO ACES 1.3 sRGB generated "
               << shader_desc->getNumTextures() << L" 2D LUT(s) and "
               << shader_desc->getNum3DTextures() << L" 3D LUT(s); LUT binding is not implemented in the native viewer yet.";
            error = ss.str();
            return false;
        }

        const char* generated_ocio = shader_desc->getShaderText();
        if (!generated_ocio || generated_ocio[0] == '\0')
        {
            error = L"OCIO generated an empty shader.";
            return false;
        }

        out_shader = R"(
Texture2D<float4> frame_tex : register(t0);
SamplerState frame_sampler : register(s0);
cbuffer ViewConstants : register(b0)
{
    float2 visible_uv_scale;
    float2 visible_uv_bias;
    float4 draw_params;
};

)";
        out_shader += generated_ocio;
        out_shader += R"(

float2 RotateCanvasUv(float2 uv)
{
    int turns = ((int)round(draw_params.x)) & 3;
    if (turns == 1)
        return float2(uv.y, 1.0 - uv.x);
    if (turns == 2)
        return float2(1.0 - uv.x, 1.0 - uv.y);
    if (turns == 3)
        return float2(1.0 - uv.y, uv.x);
    return uv;
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float2 rotated_uv = RotateCanvasUv(uv);
    float4 sample = frame_tex.Sample(frame_sampler, rotated_uv * visible_uv_scale + visible_uv_bias);
    float4 display = OCIOConvert(float4(sample.rgb, 1.0));
    return float4(display.rgb, 1.0);
}
)";
        return true;
    }
    catch (const OCIO_NAMESPACE::Exception& ex)
    {
        error = L"OCIO ACES 1.3 sRGB shader generation failed: " + WidenAscii(ex.what());
        return false;
    }
    catch (const std::exception& ex)
    {
        error = L"OCIO ACES 1.3 sRGB shader generation failed: " + WidenAscii(ex.what());
        return false;
    }
#else
    (void)out_shader;
    error = L"OCIO display transform requested, but this build was not linked with OpenColorIO.";
    return false;
#endif
}

class D3D12StreamRenderer
{
public:
    using BeforePresentCallback = void (*)(void*);

    bool Initialize(
        HWND hwnd,
        uint32_t backbuffer_count,
        UINT frame_latency,
        UINT present_duration,
        bool exclusive_fullscreen,
        DisplayTransform display_transform,
        std::wstring& error)
    {
        hwnd_ = hwnd;
        backbuffer_count_ = std::clamp<uint32_t>(backbuffer_count, 2, kMaxBackBufferCount);
        frame_latency_ = std::clamp<UINT>(frame_latency, 1, backbuffer_count_);
        present_duration_ = present_duration;
        exclusive_fullscreen_ = exclusive_fullscreen;
        display_transform_ = display_transform;
        if (!CreateDevice(error)) return false;
        if (!CreateSwapChain(error)) return false;
        if (!CreateTargets(error)) return false;
        if (!CreatePipeline(error)) return false;
        if (!CreateSync(error)) return false;
        return true;
    }

    void Shutdown()
    {
        WaitForGpu();
        frame_latency_waitable_ = nullptr;
        if (debug_overlay_upload_mapped_ && debug_overlay_upload_)
        {
            debug_overlay_upload_->Unmap(0, nullptr);
            debug_overlay_upload_mapped_ = nullptr;
        }
        debug_overlay_texture_.Reset();
        debug_overlay_upload_.Reset();
        slot_textures_.clear();
        textures_.clear();
        for (auto& buffer : backbuffers_)
            buffer.Reset();
        swapchain_.Reset();
        queue_.Reset();
        device_.Reset();
        if (fence_event_)
        {
            CloseHandle(fence_event_);
            fence_event_ = nullptr;
        }
    }

    bool Resize(std::wstring& error)
    {
        if (!swapchain_)
            return true;

        RECT rc {};
        GetClientRect(hwnd_, &rc);
        const UINT width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
        const UINT height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
        if (width == backbuffer_width_ && height == backbuffer_height_)
            return true;

        WaitForGpu();
        frame_latency_waitable_ = nullptr;
        for (auto& buffer : backbuffers_)
            buffer.Reset();
        rtv_heap_.Reset();
        std::fill(std::begin(frame_fence_values_), std::end(frame_fence_values_), 0);

        HRESULT hr = swapchain_->ResizeBuffers(
            backbuffer_count_,
            width,
            height,
            DXGI_FORMAT_R8G8B8A8_UNORM,
            kSwapchainFlags);
        if (FAILED(hr))
        {
            error = HresultMessage(L"ResizeBuffers", hr);
            return false;
        }
        if (kSwapchainFlags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
        {
            swapchain_->SetMaximumFrameLatency(frame_latency_);
            frame_latency_waitable_ = swapchain_->GetFrameLatencyWaitableObject();
        }
        else
        {
            frame_latency_waitable_ = nullptr;
        }
        backbuffer_width_ = width;
        backbuffer_height_ = height;
        ApplyPresentDuration();
        return CreateRenderTargets(error);
    }

    void SetBeforePresentCallback(BeforePresentCallback callback, void* context)
    {
        before_present_callback_ = callback;
        before_present_context_ = context;
    }

    void SetCollectDxgiStats(bool enabled)
    {
        collect_dxgi_stats_ = enabled;
    }

    void SetDebugOverlayEnabled(bool enabled)
    {
        debug_overlay_enabled_ = enabled;
    }

    void SetDebugOverlayText(const std::wstring& text)
    {
        if (text == debug_overlay_text_)
            return;
        debug_overlay_text_ = text;
        RenderDebugOverlayBitmap();
    }

    void SetCanvasRotationQuarters(int quarters)
    {
        canvas_rotation_quarters_ = ((quarters % 4) + 4) % 4;
    }

    bool PrepareTextureSrv(uint32_t slot_index, const wchar_t* texture_name, std::wstring& error)
    {
        ComPtr<ID3D12Resource> texture;
        D3D12_GPU_DESCRIPTOR_HANDLE srv {};
        return EnsureTextureSrv(slot_index, texture_name, texture, srv, error);
    }

    bool RenderTexture(
        uint32_t slot_index,
        const wchar_t* texture_name,
        uint32_t width,
        uint32_t height,
        uint32_t visible_width,
        uint32_t visible_height,
        UINT sync_interval,
        double& out_present_ms,
        RenderBreakdown* breakdown,
        std::wstring& error)
    {
        out_present_ms = 0.0;
        RenderBreakdown local_breakdown {};
        RenderBreakdown& timing = breakdown ? *breakdown : local_breakdown;
        ComPtr<ID3D12Resource> texture;
        D3D12_GPU_DESCRIPTOR_HANDLE srv {};
        LARGE_INTEGER t0 {};
        LARGE_INTEGER t1 {};
        QueryPerformanceCounter(&t0);
        if (!EnsureTextureSrv(slot_index, texture_name, texture, srv, error))
            return false;
        QueryPerformanceCounter(&t1);
        timing.bind_ms = TicksToMs(t1.QuadPart - t0.QuadPart);

        return RenderPreparedTexture(slot_index, texture.Get(), srv, width, height, visible_width, visible_height, sync_interval, out_present_ms, timing, error);
    }

    bool RenderCachedSlot(
        uint32_t slot_index,
        uint32_t width,
        uint32_t height,
        uint32_t visible_width,
        uint32_t visible_height,
        UINT sync_interval,
        double& out_present_ms,
        RenderBreakdown* breakdown,
        std::wstring& error)
    {
        out_present_ms = 0.0;
        RenderBreakdown local_breakdown {};
        RenderBreakdown& timing = breakdown ? *breakdown : local_breakdown;
        if (slot_index >= slot_textures_.size() || !slot_textures_[slot_index])
        {
            error = L"Cached slot texture is not prebound.";
            return false;
        }

        D3D12_GPU_DESCRIPTOR_HANDLE srv = srv_heap_->GetGPUDescriptorHandleForHeapStart();
        srv.ptr += static_cast<UINT64>(slot_index) * srv_stride_;
        return RenderPreparedTexture(
            slot_index,
            slot_textures_[slot_index].Get(),
            srv,
            width,
            height,
            visible_width,
            visible_height,
            sync_interval,
            out_present_ms,
            timing,
            error);
    }

    bool HasCachedSlot(uint32_t slot_index) const
    {
        return slot_index < slot_textures_.size() && slot_textures_[slot_index];
    }

    bool SharePresentFence(const std::wstring& name, std::wstring& error)
    {
        if (!device_ || !fence_)
        {
            error = L"D3D12 renderer fence is not initialized.";
            return false;
        }

        HANDLE shared_handle = nullptr;
        HRESULT hr = device_->CreateSharedHandle(fence_.Get(), nullptr, GENERIC_ALL, name.c_str(), &shared_handle);
        if (FAILED(hr) || !shared_handle)
        {
            error = HresultMessage(L"CreateSharedHandle(player present fence)", hr);
            return false;
        }
        CloseHandle(shared_handle);
        return true;
    }

    VideoMemoryStats QueryVideoMemory() const
    {
        VideoMemoryStats stats {};
        if (!adapter3_)
            return stats;

        DXGI_QUERY_VIDEO_MEMORY_INFO info {};
        if (FAILED(adapter3_->QueryVideoMemoryInfo(
                0,
                DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
                &info)))
        {
            return stats;
        }

        stats.valid = true;
        stats.usage_mib = info.CurrentUsage / dwab_stream_sizing::kMiB;
        stats.budget_mib = info.Budget / dwab_stream_sizing::kMiB;
        stats.available_mib = info.AvailableForReservation / dwab_stream_sizing::kMiB;
        return stats;
    }

private:
    bool RenderPreparedTexture(
        uint32_t,
        ID3D12Resource* texture,
        D3D12_GPU_DESCRIPTOR_HANDLE srv,
        uint32_t width,
        uint32_t height,
        uint32_t visible_width,
        uint32_t visible_height,
        UINT sync_interval,
        double& out_present_ms,
        RenderBreakdown& timing,
        std::wstring& error)
    {
        LARGE_INTEGER t0 {};
        LARGE_INTEGER t1 {};

        const UINT backbuffer_index = swapchain_->GetCurrentBackBufferIndex();
        QueryPerformanceCounter(&t0);
        WaitForFrame(backbuffer_index);
        QueryPerformanceCounter(&t1);
        timing.wait_frame_ms = TicksToMs(t1.QuadPart - t0.QuadPart);

        QueryPerformanceCounter(&t0);
        HRESULT hr = allocators_[backbuffer_index]->Reset();
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandAllocator Reset", hr);
            return false;
        }
        hr = list_->Reset(allocators_[backbuffer_index].Get(), pipeline_.Get());
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandList Reset", hr);
            return false;
        }

        D3D12_RESOURCE_BARRIER backbuffer_barrier =
            Transition(backbuffers_[backbuffer_index].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list_->ResourceBarrier(1, &backbuffer_barrier);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = RtvHandle(backbuffer_index);
        const FLOAT clear[] = { 0.02f, 0.02f, 0.02f, 1.0f };
        list_->ClearRenderTargetView(rtv, clear, 0, nullptr);
        list_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

        RECT rc {};
        GetClientRect(hwnd_, &rc);
        const float client_width = static_cast<float>(std::max<LONG>(1, rc.right - rc.left));
        const float client_height = static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top));
        visible_width = visible_width > 0 ? visible_width : width;
        visible_height = visible_height > 0 ? visible_height : height;
        const bool rotated_sideways = (canvas_rotation_quarters_ & 1) != 0;
        const uint32_t canvas_width = rotated_sideways ? visible_height : visible_width;
        const uint32_t canvas_height = rotated_sideways ? visible_width : visible_height;
        const float source_width = static_cast<float>(std::max<uint32_t>(1, canvas_width));
        const float source_height = static_cast<float>(std::max<uint32_t>(1, canvas_height));
        const float scale = std::min(client_width / source_width, client_height / source_height);
        const float draw_width = std::max(1.0f, source_width * scale);
        const float draw_height = std::max(1.0f, source_height * scale);
        D3D12_VIEWPORT viewport {};
        viewport.TopLeftX = (client_width - draw_width) * 0.5f;
        viewport.TopLeftY = (client_height - draw_height) * 0.5f;
        viewport.Width = draw_width;
        viewport.Height = draw_height;
        viewport.MaxDepth = 1.0f;
        D3D12_RECT scissor { 0, 0, std::max<LONG>(1, rc.right - rc.left), std::max<LONG>(1, rc.bottom - rc.top) };
        list_->RSSetViewports(1, &viewport);
        list_->RSSetScissorRects(1, &scissor);

        ID3D12DescriptorHeap* heaps[] = { srv_heap_.Get() };
        list_->SetDescriptorHeaps(1, heaps);
        list_->SetGraphicsRootSignature(root_signature_.Get());
        list_->SetGraphicsRootDescriptorTable(0, srv);
        const float uv_constants[8] {
            static_cast<float>(std::min<uint32_t>(visible_width, width)) / static_cast<float>(std::max<uint32_t>(1, width)),
            static_cast<float>(std::min<uint32_t>(visible_height, height)) / static_cast<float>(std::max<uint32_t>(1, height)),
            0.0f,
            0.0f,
            static_cast<float>(canvas_rotation_quarters_),
            0.0f,
            0.0f,
            0.0f
        };
        list_->SetGraphicsRoot32BitConstants(1, 8, uv_constants, 0);
        list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list_->DrawInstanced(3, 1, 0, 0);
        DrawDebugOverlay(client_width, client_height);

        std::swap(backbuffer_barrier.Transition.StateBefore, backbuffer_barrier.Transition.StateAfter);
        list_->ResourceBarrier(1, &backbuffer_barrier);

        hr = list_->Close();
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandList Close", hr);
            return false;
        }
        ID3D12CommandList* lists[] = { list_.Get() };
        QueryPerformanceCounter(&t1);
        timing.encode_ms = TicksToMs(t1.QuadPart - t0.QuadPart);
        QueryPerformanceCounter(&t0);
        queue_->ExecuteCommandLists(1, lists);
        QueryPerformanceCounter(&t1);
        timing.execute_ms = TicksToMs(t1.QuadPart - t0.QuadPart);
        QueryPerformanceCounter(&t0);
        timing.signal_value = SignalFrame(backbuffer_index);
        QueryPerformanceCounter(&t1);
        timing.signal_ms = TicksToMs(t1.QuadPart - t0.QuadPart);
        if (before_present_callback_)
            before_present_callback_(before_present_context_);
        LARGE_INTEGER before {};
        LARGE_INTEGER after {};
        QueryPerformanceCounter(&before);
        swapchain_->Present(sync_interval, 0);
        QueryPerformanceCounter(&after);
        out_present_ms = TicksToMs(after.QuadPart - before.QuadPart);
        timing.present_ms = out_present_ms;
        CaptureMediaStats(timing);
        return true;
    }

public:
    bool IsReady() const
    {
        return device_ && swapchain_ && pipeline_;
    }

    void WaitForFrameLatency()
    {
        if (frame_latency_waitable_)
            WaitForSingleObjectEx(frame_latency_waitable_, 1000, TRUE);
    }

private:
    double TicksToMs(int64_t ticks) const
    {
        return qpc_frequency_.QuadPart > 0
            ? (static_cast<double>(ticks) * 1000.0) / static_cast<double>(qpc_frequency_.QuadPart)
            : 0.0;
    }

    bool CreateDevice(std::wstring& error)
    {
        QueryPerformanceFrequency(&qpc_frequency_);
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateDXGIFactory1", hr);
            return false;
        }

        ComPtr<IDXGIAdapter1> chosen;
        for (UINT index = 0;; ++index)
        {
            ComPtr<IDXGIAdapter1> adapter;
            hr = factory_->EnumAdapters1(index, adapter.GetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(hr))
                continue;
            DXGI_ADAPTER_DESC1 desc {};
            adapter->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                continue;
            if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr)))
            {
                chosen = adapter;
                break;
            }
        }

        hr = D3D12CreateDevice(chosen.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3D12CreateDevice", hr);
            return false;
        }
        if (chosen)
            chosen.As(&adapter3_);

        D3D12_COMMAND_QUEUE_DESC queue_desc {};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME;
        hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue_.GetAddressOf()));
        if (FAILED(hr))
        {
            queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
            hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue_.GetAddressOf()));
        }
        if (FAILED(hr))
        {
            queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue_.GetAddressOf()));
        }
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommandQueue", hr);
            return false;
        }
        return true;
    }

    bool CreateSwapChain(std::wstring& error)
    {
        RECT rc {};
        GetClientRect(hwnd_, &rc);
        DXGI_SWAP_CHAIN_DESC1 desc {};
        desc.Width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
        desc.Height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = backbuffer_count_;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.Flags = kSwapchainFlags;

        ComPtr<IDXGISwapChain1> swapchain1;
        HRESULT hr = factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd_, &desc, nullptr, nullptr, swapchain1.GetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateSwapChainForHwnd", hr);
            return false;
        }
        swapchain1.As(&swapchain_);
        swapchain_.As(&media_swapchain_);
        if (kSwapchainFlags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
        {
            swapchain_->SetMaximumFrameLatency(frame_latency_);
            frame_latency_waitable_ = swapchain_->GetFrameLatencyWaitableObject();
        }
        else
        {
            frame_latency_waitable_ = nullptr;
        }
        ApplyPresentDuration();
        if (exclusive_fullscreen_)
            swapchain_->SetFullscreenState(TRUE, nullptr);
        backbuffer_width_ = desc.Width;
        backbuffer_height_ = desc.Height;
        return true;
    }

    void ApplyPresentDuration()
    {
        if (!swapchain_ || present_duration_ == 0)
            return;

        if (media_swapchain_)
            media_swapchain_->SetPresentDuration(present_duration_);
    }

    void CaptureMediaStats(RenderBreakdown& timing)
    {
        if (!collect_dxgi_stats_ || !media_swapchain_)
            return;

        DXGI_FRAME_STATISTICS_MEDIA stats {};
        if (SUCCEEDED(media_swapchain_->GetFrameStatisticsMedia(&stats)))
        {
            timing.media_stats_valid = 1;
            timing.media_present_count = stats.PresentCount;
            timing.media_present_refresh_count = stats.PresentRefreshCount;
            timing.media_sync_refresh_count = stats.SyncRefreshCount;
            timing.media_approved_duration = stats.ApprovedPresentDuration;
            timing.media_composition_mode = static_cast<uint32_t>(stats.CompositionMode);
            return;
        }

        DXGI_FRAME_STATISTICS swap_stats {};
        if (SUCCEEDED(swapchain_->GetFrameStatistics(&swap_stats)))
        {
            timing.media_stats_valid = 1;
            timing.media_present_count = swap_stats.PresentCount;
            timing.media_present_refresh_count = swap_stats.PresentRefreshCount;
            timing.media_sync_refresh_count = swap_stats.SyncRefreshCount;
        }
    }

    bool CreateRenderTargets(std::wstring& error)
    {
        D3D12_DESCRIPTOR_HEAP_DESC rtv_desc {};
        rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtv_desc.NumDescriptors = backbuffer_count_;
        HRESULT hr = device_->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(rtv_heap_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateDescriptorHeap(RTV)", hr);
            return false;
        }
        rtv_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        for (UINT i = 0; i < backbuffer_count_; ++i)
        {
            hr = swapchain_->GetBuffer(i, IID_PPV_ARGS(backbuffers_[i].GetAddressOf()));
            if (FAILED(hr))
            {
                error = HresultMessage(L"SwapChain GetBuffer", hr);
                return false;
            }
            device_->CreateRenderTargetView(backbuffers_[i].Get(), nullptr, RtvHandle(i));
        }
        return true;
    }

    bool CreateTargets(std::wstring& error)
    {
        if (!CreateRenderTargets(error))
            return false;

        D3D12_DESCRIPTOR_HEAP_DESC srv_desc {};
        srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srv_desc.NumDescriptors = dwab_stream::kMaxSlots + 1;
        srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HRESULT hr = device_->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(srv_heap_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateDescriptorHeap(SRV)", hr);
            return false;
        }
        srv_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        srv_names_.assign(dwab_stream::kMaxSlots, std::wstring());
        slot_textures_.assign(dwab_stream::kMaxSlots, ComPtr<ID3D12Resource>());

        for (UINT i = 0; i < backbuffer_count_; ++i)
        {
            hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocators_[i].GetAddressOf()));
            if (FAILED(hr))
            {
                error = HresultMessage(L"CreateCommandAllocator", hr);
                return false;
            }
        }
        return CreateDebugOverlayResources(error);
    }

    bool CreateDebugOverlayResources(std::wstring& error)
    {
        debug_overlay_upload_pitch_ = (kDebugOverlayTextureWidth * 4u + 255u) & ~255u;
        const uint64_t upload_bytes =
            static_cast<uint64_t>(debug_overlay_upload_pitch_) * kDebugOverlayTextureHeight;

        D3D12_HEAP_PROPERTIES default_heap {};
        default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC texture_desc {};
        texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texture_desc.Width = kDebugOverlayTextureWidth;
        texture_desc.Height = kDebugOverlayTextureHeight;
        texture_desc.DepthOrArraySize = 1;
        texture_desc.MipLevels = 1;
        texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texture_desc.SampleDesc.Count = 1;
        texture_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        HRESULT hr = device_->CreateCommittedResource(
            &default_heap,
            D3D12_HEAP_FLAG_NONE,
            &texture_desc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            nullptr,
            IID_PPV_ARGS(debug_overlay_texture_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommittedResource(DebugOverlayTexture)", hr);
            return false;
        }

        D3D12_HEAP_PROPERTIES upload_heap {};
        upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC upload_desc {};
        upload_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        upload_desc.Width = upload_bytes;
        upload_desc.Height = 1;
        upload_desc.DepthOrArraySize = 1;
        upload_desc.MipLevels = 1;
        upload_desc.SampleDesc.Count = 1;
        upload_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        hr = device_->CreateCommittedResource(
            &upload_heap,
            D3D12_HEAP_FLAG_NONE,
            &upload_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr,
            IID_PPV_ARGS(debug_overlay_upload_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommittedResource(DebugOverlayUpload)", hr);
            return false;
        }

        hr = debug_overlay_upload_->Map(0, nullptr, reinterpret_cast<void**>(&debug_overlay_upload_mapped_));
        if (FAILED(hr) || !debug_overlay_upload_mapped_)
        {
            error = HresultMessage(L"Map(DebugOverlayUpload)", hr);
            return false;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc {};
        srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Texture2D.MipLevels = 1;

        D3D12_CPU_DESCRIPTOR_HANDLE cpu = srv_heap_->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(dwab_stream::kMaxSlots) * srv_stride_;
        device_->CreateShaderResourceView(debug_overlay_texture_.Get(), &srv_desc, cpu);

        RenderDebugOverlayBitmap();
        return true;
    }

    static const uint8_t* DebugGlyph(wchar_t c)
    {
        c = static_cast<wchar_t>(std::towupper(c));
        static constexpr uint8_t space[7] { 0, 0, 0, 0, 0, 0, 0 };
        static constexpr uint8_t zero[7]  { 0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e };
        static constexpr uint8_t one[7]   { 0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e };
        static constexpr uint8_t two[7]   { 0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f };
        static constexpr uint8_t three[7] { 0x1e, 0x01, 0x01, 0x0e, 0x01, 0x01, 0x1e };
        static constexpr uint8_t four[7]  { 0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02 };
        static constexpr uint8_t five[7]  { 0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e };
        static constexpr uint8_t six[7]   { 0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e };
        static constexpr uint8_t seven[7] { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 };
        static constexpr uint8_t eight[7] { 0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e };
        static constexpr uint8_t nine[7]  { 0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c };
        static constexpr uint8_t a[7]     { 0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 };
        static constexpr uint8_t b[7]     { 0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e };
        static constexpr uint8_t c_[7]    { 0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e };
        static constexpr uint8_t d[7]     { 0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e };
        static constexpr uint8_t e[7]     { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f };
        static constexpr uint8_t f[7]     { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10 };
        static constexpr uint8_t g[7]     { 0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0e };
        static constexpr uint8_t h[7]     { 0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 };
        static constexpr uint8_t i[7]     { 0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e };
        static constexpr uint8_t j[7]     { 0x01, 0x01, 0x01, 0x01, 0x11, 0x11, 0x0e };
        static constexpr uint8_t k[7]     { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 };
        static constexpr uint8_t l[7]     { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f };
        static constexpr uint8_t m[7]     { 0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11 };
        static constexpr uint8_t n[7]     { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 };
        static constexpr uint8_t o[7]     { 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e };
        static constexpr uint8_t p[7]     { 0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10 };
        static constexpr uint8_t q[7]     { 0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d };
        static constexpr uint8_t r[7]     { 0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11 };
        static constexpr uint8_t s[7]     { 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e };
        static constexpr uint8_t t[7]     { 0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 };
        static constexpr uint8_t u[7]     { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e };
        static constexpr uint8_t v[7]     { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04 };
        static constexpr uint8_t w[7]     { 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0a };
        static constexpr uint8_t x[7]     { 0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11 };
        static constexpr uint8_t y[7]     { 0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04 };
        static constexpr uint8_t z[7]     { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f };
        static constexpr uint8_t dot[7]   { 0, 0, 0, 0, 0, 0x0c, 0x0c };
        static constexpr uint8_t slash[7] { 0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10 };
        static constexpr uint8_t colon[7] { 0, 0x0c, 0x0c, 0, 0x0c, 0x0c, 0 };
        static constexpr uint8_t dash[7]  { 0, 0, 0, 0x1f, 0, 0, 0 };

        switch (c)
        {
        case L'0': return zero;  case L'1': return one;   case L'2': return two;
        case L'3': return three; case L'4': return four;  case L'5': return five;
        case L'6': return six;   case L'7': return seven; case L'8': return eight;
        case L'9': return nine;  case L'A': return a;     case L'B': return b;
        case L'C': return c_;    case L'D': return d;     case L'E': return e;
        case L'F': return f;     case L'G': return g;     case L'H': return h;
        case L'I': return i;     case L'J': return j;     case L'K': return k;
        case L'L': return l;     case L'M': return m;     case L'N': return n;
        case L'O': return o;     case L'P': return p;     case L'Q': return q;
        case L'R': return r;     case L'S': return s;     case L'T': return t;
        case L'U': return u;     case L'V': return v;     case L'W': return w;
        case L'X': return x;     case L'Y': return y;     case L'Z': return z;
        case L'.': return dot;   case L'/': return slash; case L':': return colon;
        case L'-': return dash;
        default: return space;
        }
    }

    void PutOverlayPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        if (!debug_overlay_upload_mapped_ ||
            x < 0 || y < 0 ||
            x >= static_cast<int>(kDebugOverlayTextureWidth) ||
            y >= static_cast<int>(kDebugOverlayTextureHeight))
        {
            return;
        }
        uint8_t* dst = debug_overlay_upload_mapped_ + static_cast<size_t>(y) * debug_overlay_upload_pitch_ + static_cast<size_t>(x) * 4u;
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = a;
    }

    void DrawOverlayGlyph(int x, int y, wchar_t c, int scale, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        const uint8_t* glyph = DebugGlyph(c);
        for (int row = 0; row < 7; ++row)
        {
            for (int col = 0; col < 5; ++col)
            {
                if ((glyph[row] & (1u << (4 - col))) == 0)
                    continue;
                for (int yy = 0; yy < scale; ++yy)
                {
                    for (int xx = 0; xx < scale; ++xx)
                        PutOverlayPixel(x + col * scale + xx, y + row * scale + yy, r, g, b, a);
                }
            }
        }
    }

    void DrawOverlayText(int x, int y, const std::wstring& text, int scale, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        const int origin_x = x;
        const int advance = 6 * scale;
        const int line_height = 9 * scale;
        for (wchar_t c : text)
        {
            if (c == L'\r')
                continue;
            if (c == L'\n')
            {
                x = origin_x;
                y += line_height;
                continue;
            }
            DrawOverlayGlyph(x, y, c, scale, r, g, b, a);
            x += advance;
        }
    }

    void RenderDebugOverlayBitmap()
    {
        if (!debug_overlay_upload_mapped_)
            return;

        const uint8_t panel_r = 8;
        const uint8_t panel_g = 10;
        const uint8_t panel_b = 12;
        for (uint32_t y = 0; y < kDebugOverlayTextureHeight; ++y)
        {
            uint8_t* dst = debug_overlay_upload_mapped_ + static_cast<size_t>(y) * debug_overlay_upload_pitch_;
            for (uint32_t x = 0; x < kDebugOverlayTextureWidth; ++x)
            {
                dst[x * 4u + 0u] = panel_r;
                dst[x * 4u + 1u] = panel_g;
                dst[x * 4u + 2u] = panel_b;
                dst[x * 4u + 3u] = 215u;
            }
        }

        for (uint32_t x = 0; x < kDebugOverlayTextureWidth; ++x)
        {
            PutOverlayPixel(static_cast<int>(x), 0, 83, 105, 120, 255);
            PutOverlayPixel(static_cast<int>(x), static_cast<int>(kDebugOverlayTextureHeight - 1), 83, 105, 120, 255);
        }
        for (uint32_t y = 0; y < kDebugOverlayTextureHeight; ++y)
        {
            PutOverlayPixel(0, static_cast<int>(y), 83, 105, 120, 255);
            PutOverlayPixel(static_cast<int>(kDebugOverlayTextureWidth - 1), static_cast<int>(y), 83, 105, 120, 255);
        }

        DrawOverlayText(16, 12, L"DWAB DEBUG", 2, 130, 218, 255, 255);
        DrawOverlayText(16, 44, debug_overlay_text_, 2, 235, 244, 249, 255);
        debug_overlay_dirty_ = true;
    }

    void UploadDebugOverlayIfNeeded(ID3D12GraphicsCommandList* list)
    {
        if (!debug_overlay_dirty_ || !debug_overlay_texture_ || !debug_overlay_upload_)
            return;

        D3D12_RESOURCE_BARRIER barrier = Transition(
            debug_overlay_texture_.Get(),
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &barrier);

        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = debug_overlay_texture_.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;

        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = debug_overlay_upload_.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = 0;
        src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        src.PlacedFootprint.Footprint.Width = kDebugOverlayTextureWidth;
        src.PlacedFootprint.Footprint.Height = kDebugOverlayTextureHeight;
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch = debug_overlay_upload_pitch_;

        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        debug_overlay_dirty_ = false;
    }

    void DrawDebugOverlay(float client_width, float client_height)
    {
        if (!debug_overlay_enabled_ || !debug_overlay_texture_ || !debug_overlay_pipeline_)
            return;

        UploadDebugOverlayIfNeeded(list_.Get());

        D3D12_VIEWPORT overlay_viewport {};
        overlay_viewport.Width = client_width;
        overlay_viewport.Height = client_height;
        overlay_viewport.MaxDepth = 1.0f;
        list_->RSSetViewports(1, &overlay_viewport);

        D3D12_GPU_DESCRIPTOR_HANDLE overlay_srv = srv_heap_->GetGPUDescriptorHandleForHeapStart();
        overlay_srv.ptr += static_cast<UINT64>(dwab_stream::kMaxSlots) * srv_stride_;

        const float overlay_width = std::min<float>(
            static_cast<float>(kDebugOverlayWidth),
            std::max(1.0f, client_width - static_cast<float>(kDebugOverlayPadding * 2)));
        const float overlay_height = std::min<float>(
            static_cast<float>(kDebugOverlayHeight),
            std::max(1.0f, client_height - static_cast<float>(kDebugOverlayPadding * 2)));
        const float left = (static_cast<float>(kDebugOverlayPadding) / client_width) * 2.0f - 1.0f;
        const float right = ((static_cast<float>(kDebugOverlayPadding) + overlay_width) / client_width) * 2.0f - 1.0f;
        const float top = 1.0f - (static_cast<float>(kDebugOverlayPadding) / client_height) * 2.0f;
        const float bottom = 1.0f - ((static_cast<float>(kDebugOverlayPadding) + overlay_height) / client_height) * 2.0f;
        const float constants[8] {
            1.0f,
            1.0f,
            0.0f,
            0.0f,
            left,
            top,
            right,
            bottom
        };

        list_->SetPipelineState(debug_overlay_pipeline_.Get());
        list_->SetGraphicsRootDescriptorTable(0, overlay_srv);
        list_->SetGraphicsRoot32BitConstants(1, 8, constants, 0);
        list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list_->DrawInstanced(6, 1, 0, 0);
        list_->SetPipelineState(pipeline_.Get());
    }

    bool CreatePipeline(std::wstring& error)
    {
        D3D12_DESCRIPTOR_RANGE range {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = 0;
        range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER parameters[2] {};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        parameters[0].DescriptorTable.NumDescriptorRanges = 1;
        parameters[0].DescriptorTable.pDescriptorRanges = &range;

        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters[1].Constants.ShaderRegister = 0;
        parameters[1].Constants.RegisterSpace = 0;
        parameters[1].Constants.Num32BitValues = 8;

        D3D12_STATIC_SAMPLER_DESC sampler {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC root_desc {};
        root_desc.NumParameters = _countof(parameters);
        root_desc.pParameters = parameters;
        root_desc.NumStaticSamplers = 1;
        root_desc.pStaticSamplers = &sampler;
        root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> root_blob;
        ComPtr<ID3DBlob> root_error;
        HRESULT hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, root_blob.GetAddressOf(), root_error.GetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3D12SerializeRootSignature", hr);
            return false;
        }
        hr = device_->CreateRootSignature(0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(), IID_PPV_ARGS(root_signature_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateRootSignature", hr);
            return false;
        }

        constexpr const char* vertex_shader = R"(
struct VSOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut main(uint id : SV_VertexID)
{
    float2 pos[3] = { float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0) };
    float2 uv[3] = { float2(0.0, 1.0), float2(0.0, -1.0), float2(2.0, 1.0) };
    VSOut outv;
    outv.position = float4(pos[id], 0.0, 1.0);
    outv.uv = uv[id];
    return outv;
}
)";

        constexpr const char* pixel_shader = R"(
Texture2D<float4> frame_tex : register(t0);
SamplerState frame_sampler : register(s0);
cbuffer ViewConstants : register(b0)
{
    float2 visible_uv_scale;
    float2 visible_uv_bias;
    float4 draw_params;
};

float2 RotateCanvasUv(float2 uv)
{
    int turns = ((int)round(draw_params.x)) & 3;
    if (turns == 1)
        return float2(uv.y, 1.0 - uv.x);
    if (turns == 2)
        return float2(1.0 - uv.x, 1.0 - uv.y);
    if (turns == 3)
        return float2(1.0 - uv.y, uv.x);
    return uv;
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float2 rotated_uv = RotateCanvasUv(uv);
    float4 c = frame_tex.Sample(frame_sampler, rotated_uv * visible_uv_scale + visible_uv_bias);
    // Raw viewport path: no color transform before the swapchain. SDR UNORM
    // scanout will still clamp display output, but cached BC6U data is untouched.
    return float4(c.rgb, 1.0);
}
)";
        constexpr const char* overlay_vertex_shader = R"(
cbuffer DrawConstants : register(b0)
{
    float2 unused_uv_scale;
    float2 unused_uv_bias;
    float4 overlay_rect;
};

struct VSOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut main(uint id : SV_VertexID)
{
    float2 pos[6] = {
        float2(overlay_rect.x, overlay_rect.y),
        float2(overlay_rect.z, overlay_rect.y),
        float2(overlay_rect.x, overlay_rect.w),
        float2(overlay_rect.x, overlay_rect.w),
        float2(overlay_rect.z, overlay_rect.y),
        float2(overlay_rect.z, overlay_rect.w)
    };
    float2 uv[6] = {
        float2(0.0, 0.0),
        float2(1.0, 0.0),
        float2(0.0, 1.0),
        float2(0.0, 1.0),
        float2(1.0, 0.0),
        float2(1.0, 1.0)
    };
    VSOut outv;
    outv.position = float4(pos[id], 0.0, 1.0);
    outv.uv = uv[id];
    return outv;
}
)";

        constexpr const char* overlay_pixel_shader = R"(
Texture2D<float4> overlay_tex : register(t0);
SamplerState overlay_sampler : register(s0);

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return overlay_tex.Sample(overlay_sampler, uv);
}
)";

        ComPtr<ID3DBlob> vs;
        ComPtr<ID3DBlob> ps;
        ComPtr<ID3DBlob> overlay_vs;
        ComPtr<ID3DBlob> overlay_ps;
        ComPtr<ID3DBlob> shader_error;
        hr = D3DCompile(vertex_shader, strlen(vertex_shader), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, vs.GetAddressOf(), shader_error.ReleaseAndGetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3DCompile(VS)", hr);
            return false;
        }
        std::string ocio_pixel_shader;
        const char* selected_pixel_shader = pixel_shader;
        if (display_transform_ == DisplayTransform::OcioAces13Srgb)
        {
            if (!BuildOcioAces13SrgbPixelShader(ocio_pixel_shader, error))
                return false;
            selected_pixel_shader = ocio_pixel_shader.c_str();
        }
        hr = D3DCompile(selected_pixel_shader, strlen(selected_pixel_shader), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, ps.GetAddressOf(), shader_error.ReleaseAndGetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3DCompile(PS)", hr);
            return false;
        }
        hr = D3DCompile(overlay_vertex_shader, strlen(overlay_vertex_shader), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, overlay_vs.GetAddressOf(), shader_error.ReleaseAndGetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3DCompile(Overlay VS)", hr);
            return false;
        }
        hr = D3DCompile(overlay_pixel_shader, strlen(overlay_pixel_shader), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, overlay_ps.GetAddressOf(), shader_error.ReleaseAndGetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3DCompile(Overlay PS)", hr);
            return false;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso {};
        pso.pRootSignature = root_signature_.Get();
        pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pso.SampleDesc.Count = 1;
        hr = device_->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(pipeline_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateGraphicsPipelineState", hr);
            return false;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC overlay_pso = pso;
        overlay_pso.VS = { overlay_vs->GetBufferPointer(), overlay_vs->GetBufferSize() };
        overlay_pso.PS = { overlay_ps->GetBufferPointer(), overlay_ps->GetBufferSize() };
        overlay_pso.BlendState.RenderTarget[0].BlendEnable = TRUE;
        overlay_pso.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
        overlay_pso.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        overlay_pso.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        overlay_pso.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        overlay_pso.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        overlay_pso.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        hr = device_->CreateGraphicsPipelineState(&overlay_pso, IID_PPV_ARGS(debug_overlay_pipeline_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateGraphicsPipelineState(DebugOverlay)", hr);
            return false;
        }

        hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), pipeline_.Get(), IID_PPV_ARGS(list_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommandList", hr);
            return false;
        }
        list_->Close();
        return true;
    }

    bool CreateSync(std::wstring& error)
    {
        HRESULT hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(fence_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateFence", hr);
            return false;
        }
        fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fence_event_)
        {
            error = L"CreateEventW fence failed.";
            return false;
        }
        return true;
    }

    bool OpenTexture(const wchar_t* texture_name, ComPtr<ID3D12Resource>& out_texture, std::wstring& error)
    {
        const std::wstring name = texture_name;
        auto found = textures_.find(name);
        if (found != textures_.end())
        {
            out_texture = found->second;
            return true;
        }

        HANDLE shared_handle = nullptr;
        HRESULT hr = device_->OpenSharedHandleByName(texture_name, GENERIC_ALL, &shared_handle);
        if (FAILED(hr) || !shared_handle)
        {
            error = HresultMessage(L"OpenSharedHandleByName", hr);
            return false;
        }

        ComPtr<ID3D12Resource> texture;
        hr = device_->OpenSharedHandle(shared_handle, IID_PPV_ARGS(texture.GetAddressOf()));
        CloseHandle(shared_handle);
        if (FAILED(hr) || !texture)
        {
            error = HresultMessage(L"OpenSharedHandle(texture)", hr);
            return false;
        }
        textures_[name] = texture;
        out_texture = texture;
        return true;
    }

    bool EnsureTextureSrv(
        uint32_t slot_index,
        const wchar_t* texture_name,
        ComPtr<ID3D12Resource>& out_texture,
        D3D12_GPU_DESCRIPTOR_HANDLE& out_srv,
        std::wstring& error)
    {
        if (slot_index >= dwab_stream::kMaxSlots)
        {
            error = L"Slot index exceeds descriptor heap.";
            return false;
        }

        if (!OpenTexture(texture_name, out_texture, error))
            return false;

        if (slot_index >= srv_names_.size())
            srv_names_.resize(dwab_stream::kMaxSlots);
        if (slot_index >= slot_textures_.size())
            slot_textures_.resize(dwab_stream::kMaxSlots);

        if (srv_names_[slot_index] != texture_name)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc {};
            srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv_desc.Format = out_texture->GetDesc().Format;
            srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv_desc.Texture2D.MipLevels = 1;

            D3D12_CPU_DESCRIPTOR_HANDLE cpu = srv_heap_->GetCPUDescriptorHandleForHeapStart();
            cpu.ptr += static_cast<SIZE_T>(slot_index) * srv_stride_;
            device_->CreateShaderResourceView(out_texture.Get(), &srv_desc, cpu);
            srv_names_[slot_index] = texture_name;
        }
        slot_textures_[slot_index] = out_texture;

        out_srv = srv_heap_->GetGPUDescriptorHandleForHeapStart();
        out_srv.ptr += static_cast<UINT64>(slot_index) * srv_stride_;
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE RtvHandle(UINT index) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * rtv_stride_;
        return handle;
    }

    void WaitForGpu()
    {
        if (!queue_ || !fence_)
            return;
        const uint64_t value = ++fence_value_;
        if (FAILED(queue_->Signal(fence_.Get(), value)))
            return;
        if (fence_->GetCompletedValue() < value)
        {
            fence_->SetEventOnCompletion(value, fence_event_);
            WaitForSingleObject(fence_event_, INFINITE);
        }
    }

    void WaitForFrame(UINT backbuffer_index)
    {
        if (!fence_ || backbuffer_index >= backbuffer_count_)
            return;
        const uint64_t value = frame_fence_values_[backbuffer_index];
        if (value == 0 || fence_->GetCompletedValue() >= value)
            return;
        fence_->SetEventOnCompletion(value, fence_event_);
        WaitForSingleObject(fence_event_, INFINITE);
    }

    uint64_t SignalFrame(UINT backbuffer_index)
    {
        if (!queue_ || !fence_ || backbuffer_index >= backbuffer_count_)
            return 0;
        const uint64_t value = ++fence_value_;
        if (SUCCEEDED(queue_->Signal(fence_.Get(), value)))
        {
            frame_fence_values_[backbuffer_index] = value;
            return value;
        }
        return 0;
    }

    HWND hwnd_ = nullptr;
    ComPtr<IDXGIFactory6> factory_;
    ComPtr<IDXGIAdapter3> adapter3_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swapchain_;
    ComPtr<IDXGISwapChainMedia> media_swapchain_;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    ComPtr<ID3D12DescriptorHeap> srv_heap_;
    ComPtr<ID3D12CommandAllocator> allocators_[kMaxBackBufferCount];
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12RootSignature> root_signature_;
    ComPtr<ID3D12PipelineState> pipeline_;
    ComPtr<ID3D12PipelineState> debug_overlay_pipeline_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12Resource> debug_overlay_texture_;
    ComPtr<ID3D12Resource> debug_overlay_upload_;
    ComPtr<ID3D12Resource> backbuffers_[kMaxBackBufferCount];
    std::map<std::wstring, ComPtr<ID3D12Resource>> textures_;
    std::vector<std::wstring> srv_names_;
    std::vector<ComPtr<ID3D12Resource>> slot_textures_;
    std::wstring debug_overlay_text_;
    uint8_t* debug_overlay_upload_mapped_ = nullptr;
    uint32_t debug_overlay_upload_pitch_ = 0;
    UINT rtv_stride_ = 0;
    UINT srv_stride_ = 0;
    UINT backbuffer_width_ = 0;
    UINT backbuffer_height_ = 0;
    uint64_t fence_value_ = 0;
    uint32_t backbuffer_count_ = kDefaultBackBufferCount;
    UINT frame_latency_ = kDefaultSwapchainFrameLatency;
    UINT present_duration_ = 1;
    bool exclusive_fullscreen_ = false;
    bool collect_dxgi_stats_ = false;
    bool debug_overlay_enabled_ = false;
    bool debug_overlay_dirty_ = false;
    int canvas_rotation_quarters_ = 0;
    DisplayTransform display_transform_ = DisplayTransform::Linear;
    uint64_t frame_fence_values_[kMaxBackBufferCount] {};
    HANDLE fence_event_ = nullptr;
    HANDLE frame_latency_waitable_ = nullptr;
    LARGE_INTEGER qpc_frequency_ {};
    BeforePresentCallback before_present_callback_ = nullptr;
    void* before_present_context_ = nullptr;
};

struct PresentSample
{
    uint32_t frame = 0;
    double present_ms = 0.0;
    double frame_ms = 0.0;
    uint32_t visual_drop = 0;
    uint32_t cadence_jitter = 0;
    uint32_t sequence_drop = 0;
    uint32_t hard_drop = 0;
    uint32_t miss = 0;
    uint32_t resident = 0;
    uint32_t ram_cached = 0;
    uint32_t ram_cached_lead = 0;
    uint64_t uploads = 0;
    uint64_t prepares = 0;
    double prepare_ms = 0.0;
    double upload_ms = 0.0;
    double wait_latency_ms = 0.0;
    double service_ms = 0.0;
    double lookup_ms = 0.0;
    double render_ms = 0.0;
    double bind_ms = 0.0;
    double wait_backbuffer_ms = 0.0;
    double encode_ms = 0.0;
    double execute_ms = 0.0;
    double signal_ms = 0.0;
    uint32_t held = 0;
    uint32_t display_drop = 0;
    uint32_t media_valid = 0;
    uint32_t media_present_count = 0;
    uint32_t media_present_refresh_count = 0;
    uint32_t media_sync_refresh_count = 0;
    uint32_t media_refresh_delta = 0;
};

struct PresentStats
{
    LARGE_INTEGER frequency {};
    LARGE_INTEGER last_frame {};
    uint64_t frames = 0;
    uint64_t slow_frames = 0;
    uint64_t visual_drop_frames = 0;
    uint64_t hard_drop_frames = 0;
    uint64_t jitter_frames = 0;
    uint64_t sequence_drop_frames = 0;
    uint64_t display_drop_frames = 0;
    uint64_t display_stat_frames = 0;
    uint64_t missed_frames = 0;
    uint64_t held_frames = 0;
    uint64_t samples_written = 0;
    double measured_fps = 0.0;
    double max_frame_ms = 0.0;
    double last_present_ms = 0.0;
    bool have_media_stats = false;
    bool have_sequence_frame = false;
    int last_sequence_frame = -1;
    uint32_t last_media_present_count = 0;
    uint32_t last_media_present_refresh_count = 0;
    uint32_t last_media_sync_refresh_count = 0;
    std::vector<PresentSample> samples;

    void Initialize(bool keep_samples)
    {
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&last_frame);
        frames = 0;
        slow_frames = 0;
        visual_drop_frames = 0;
        hard_drop_frames = 0;
        jitter_frames = 0;
        sequence_drop_frames = 0;
        display_drop_frames = 0;
        display_stat_frames = 0;
        missed_frames = 0;
        held_frames = 0;
        samples_written = 0;
        measured_fps = 0.0;
        max_frame_ms = 0.0;
        last_present_ms = 0.0;
        have_media_stats = false;
        have_sequence_frame = false;
        last_sequence_frame = -1;
        last_media_present_count = 0;
        last_media_present_refresh_count = 0;
        last_media_sync_refresh_count = 0;
        samples.clear();
        if (keep_samples)
            samples.reserve(24000);
    }

    void ResetClock()
    {
        QueryPerformanceCounter(&last_frame);
    }

    void ResetDisplayStatsBaseline()
    {
        have_media_stats = false;
        last_media_present_count = 0;
        last_media_present_refresh_count = 0;
        last_media_sync_refresh_count = 0;
    }

    void ResetSequenceBaseline()
    {
        have_sequence_frame = false;
        last_sequence_frame = -1;
    }

    double TicksToMs(int64_t ticks) const
    {
        return frequency.QuadPart > 0
            ? (static_cast<double>(ticks) * 1000.0) / static_cast<double>(frequency.QuadPart)
            : 0.0;
    }

    void Record(
        int frame,
        bool presented,
        double present_ms,
        double target_ms,
        const dwab_stream::SharedState* stream,
        double wait_latency_ms,
        double lookup_ms,
        double render_ms,
        bool held = false,
        RenderBreakdown breakdown = {},
        double service_ms = 0.0,
        bool sequence_check = false,
        int total_frames = 0)
    {
        LARGE_INTEGER now {};
        QueryPerformanceCounter(&now);
        const double frame_ms = TicksToMs(now.QuadPart - last_frame.QuadPart);
        last_frame = now;
        const bool cadence_jitter = held || std::abs(frame_ms - target_ms) > 0.75;
        const bool hard_drop = held || frame_ms > target_ms * 1.5;
        const bool visible_timing_drop = held || frame_ms > target_ms + 3.0;
        bool display_drop = false;
        uint32_t media_refresh_delta = 0;
        if (presented && breakdown.media_stats_valid)
        {
            ++display_stat_frames;
            if (have_media_stats)
            {
                media_refresh_delta = breakdown.media_present_refresh_count - last_media_present_refresh_count;
                const uint32_t present_delta = breakdown.media_present_count - last_media_present_count;
                display_drop = held || present_delta != 1 || media_refresh_delta > 1;
            }
            have_media_stats = true;
            last_media_present_count = breakdown.media_present_count;
            last_media_present_refresh_count = breakdown.media_present_refresh_count;
            last_media_sync_refresh_count = breakdown.media_sync_refresh_count;
        }
        bool sequence_drop = false;
        if (presented && sequence_check && total_frames > 1)
        {
            if (have_sequence_frame)
            {
                const int expected_frame = (last_sequence_frame + 1) % total_frames;
                sequence_drop = frame != expected_frame;
            }
            have_sequence_frame = true;
            last_sequence_frame = frame;
        }
        else if (!sequence_check)
        {
            ResetSequenceBaseline();
        }

        const bool visual_drop = !presented || held || hard_drop || visible_timing_drop || display_drop || sequence_drop;
        if (presented)
        {
            ++frames;
            last_present_ms = present_ms;
            max_frame_ms = std::max(max_frame_ms, frame_ms);
            if (visual_drop)
                ++visual_drop_frames;
            if (cadence_jitter)
                ++jitter_frames;
            if (sequence_drop)
                ++sequence_drop_frames;
            if (hard_drop)
            {
                ++hard_drop_frames;
                ++slow_frames;
            }
            if (display_drop)
                ++display_drop_frames;
            measured_fps = frame_ms > 0.0 ? 1000.0 / frame_ms : 0.0;
            if (held)
                ++held_frames;
        }
        else
        {
            ++missed_frames;
            ++visual_drop_frames;
            ++hard_drop_frames;
            ++display_drop_frames;
            ++slow_frames;
        }

        if (!samples.empty() || samples.capacity() > 0)
        {
            samples.push_back(PresentSample {
                static_cast<uint32_t>(std::max(0, frame)),
                present_ms,
                frame_ms,
                visual_drop ? 1u : 0u,
                cadence_jitter ? 1u : 0u,
                sequence_drop ? 1u : 0u,
                hard_drop ? 1u : 0u,
                presented ? 0u : 1u,
                stream ? static_cast<uint32_t>(std::max<int32_t>(0, stream->resident_count)) : 0u,
                stream ? static_cast<uint32_t>(std::max<int32_t>(0, stream->ram_cached_count)) : 0u,
                stream ? static_cast<uint32_t>(std::max<int32_t>(0, stream->ram_cached_lead)) : 0u,
                stream ? stream->uploads : 0u,
                stream ? stream->prepares : 0u,
                stream ? stream->last_prepare_ms : 0.0,
                stream ? stream->last_upload_ms : 0.0,
                wait_latency_ms,
                service_ms,
                lookup_ms,
                render_ms,
                breakdown.bind_ms,
                breakdown.wait_frame_ms,
                breakdown.encode_ms,
                breakdown.execute_ms,
                breakdown.signal_ms,
                held ? 1u : 0u,
                display_drop ? 1u : 0u,
                breakdown.media_stats_valid,
                breakdown.media_present_count,
                breakdown.media_present_refresh_count,
                breakdown.media_sync_refresh_count,
                media_refresh_delta
            });
        }
    }
};

struct CachedPlaybackFrame
{
    int frame = 0;
    int slot = -1;
    dwab_stream::SlotState slot_state {};
};

struct App
{
    Options options;
    ProcessHandle sidecar;
    SharedView stream;
    D3D12StreamRenderer renderer;
    dwab_stream::SharedState snapshot {};
    int current_frame = 0;
    bool playing = true;
    bool quit = false;
    std::atomic<bool> simple_control_running { false };
    std::thread simple_control_thread;
    std::atomic<int> producer_anchor_frame { 0 };
    std::mutex cache_mutex;
    int misses = 0;
    int underruns = 0;
    std::vector<int> frame_to_slot;
    std::vector<uint64_t> frame_to_serial;
    PresentStats present_stats;
    uint32_t protected_slot_cursor = 0;
    double last_wait_latency_ms = 0.0;
    double last_service_ms = 0.0;
    bool last_presented = true;
    std::vector<CachedPlaybackFrame> cache_only_frames;
    size_t cache_only_index = 0;
    int pending_producer_frame = -1;
    uint64_t producer_upload_tick = 0;
    bool permit_before_present = false;
    bool play_clock_valid = false;
    PlayerClock::time_point play_clock_epoch {};
    uint64_t play_clock_tick = 1;
    int play_clock_start_frame = 0;
    size_t cache_only_start_index = 0;
    int canvas_rotation_quarters = 0;
    bool debug_overlay_visible = false;
    std::wstring debug_overlay_text;
    VideoMemoryStats debug_video_memory {};
    std::chrono::steady_clock::time_point next_debug_overlay_update {};
};

App* g_app = nullptr;

void DestroyDebugOverlay()
{
    if (!g_app)
        return;
    g_app->renderer.SetDebugOverlayEnabled(false);
}

std::wstring BuildDebugOverlayText()
{
    if (!g_app)
        return {};

    if (!g_app->playing || !g_app->debug_video_memory.valid)
        g_app->debug_video_memory = g_app->renderer.QueryVideoMemory();
    const int total_frames = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));

    std::wstringstream ss;
    ss << L"FRAME  " << g_app->current_frame << L" / " << (total_frames - 1) << L"\n";
    ss << std::fixed << std::setprecision(1)
       << L"FPS    " << g_app->present_stats.measured_fps << L"\n";
    ss << L"VDROP  " << g_app->present_stats.visual_drop_frames
       << L"   SEQ " << g_app->present_stats.sequence_drop_frames << L"\n";
    ss << L"JIT    " << g_app->present_stats.jitter_frames
       << L"   HARD " << g_app->present_stats.hard_drop_frames << L"\n";
    ss << L"DDROP  ";
    if (g_app->present_stats.display_stat_frames > 1)
    {
        ss << g_app->present_stats.display_drop_frames
           << L"   DST " << g_app->present_stats.display_stat_frames << L"\n";
    }
    else
    {
        ss << L"n/a"
           << L"   DST " << g_app->present_stats.display_stat_frames << L"\n";
    }
    ss << L"ROT    " << (g_app->canvas_rotation_quarters * 90) << L" deg\n";
    ss << L"VRAM   ";
    if (g_app->debug_video_memory.valid)
    {
        ss << g_app->debug_video_memory.usage_mib << L" / "
           << g_app->debug_video_memory.budget_mib << L" MiB";
    }
    else
    {
        ss << L"n/a";
    }
    return ss.str();
}

void UpdateDebugOverlay(bool force = false)
{
    if (!g_app || !g_app->debug_overlay_visible)
        return;

    const auto now = std::chrono::steady_clock::now();
    if (!force && now < g_app->next_debug_overlay_update)
        return;

    g_app->debug_overlay_text = BuildDebugOverlayText();
    g_app->next_debug_overlay_update = now + std::chrono::milliseconds(250);
    g_app->renderer.SetDebugOverlayText(g_app->debug_overlay_text);
}

void ToggleDebugOverlay(HWND parent)
{
    (void)parent;
    if (!g_app)
        return;

    g_app->debug_overlay_visible = !g_app->debug_overlay_visible;
    g_app->present_stats.ResetDisplayStatsBaseline();
    g_app->renderer.SetCollectDxgiStats(g_app->options.dxgi_stats);
    g_app->renderer.SetDebugOverlayEnabled(g_app->debug_overlay_visible);
    if (g_app->debug_overlay_visible)
        UpdateDebugOverlay(true);
}

void ResetPlaybackClock(App& app)
{
    app.play_clock_valid = false;
    app.play_clock_tick = 1;
    app.present_stats.ResetSequenceBaseline();
}

void EnsurePlaybackClock(App& app)
{
    if (app.play_clock_valid)
        return;

    app.play_clock_valid = true;
    app.play_clock_epoch = PlayerClock::now();
    app.play_clock_tick = 1;
    app.play_clock_start_frame = app.current_frame;
    app.cache_only_start_index = app.cache_only_index;
}

PlayerClock::time_point PlaybackTickDeadline(const App& app, PlayerClock::duration frame_duration)
{
    return app.play_clock_epoch + (frame_duration * static_cast<int64_t>(app.play_clock_tick));
}

int PlaybackClockFrame(const App& app, int total)
{
    return WrapFrame(app.play_clock_start_frame + static_cast<int>(app.play_clock_tick), total);
}

size_t PlaybackClockCacheIndex(const App& app)
{
    if (app.cache_only_frames.empty())
        return 0;
    return (app.cache_only_start_index + static_cast<size_t>(app.play_clock_tick)) % app.cache_only_frames.size();
}

void AdvancePlaybackClock(App& app)
{
    ++app.play_clock_tick;
}

void DeferPlaybackClock(App& app, PlayerClock::duration frame_duration)
{
    // Keep the desired frame fixed, but move the next deadline forward. This
    // lets a missing frame recover without the producer chasing an ever-
    // advancing timeline or the render loop spinning on a past deadline.
    app.play_clock_epoch += frame_duration;
}

void RephasePlaybackClockIfBehind(
    App& app,
    PlayerClock::duration frame_duration,
    int submit_lead_ms)
{
    if (!app.play_clock_valid)
        return;

    const auto next_present_time = PlaybackTickDeadline(app, frame_duration);
    const auto submit_lead = std::chrono::milliseconds(std::max(0, submit_lead_ms));
    const auto latest_submit_time = next_present_time - submit_lead;
    const auto now = PlayerClock::now();

    if (now <= latest_submit_time + std::chrono::milliseconds(1))
        return;

    // If the desktop scheduler or Present stalls us, do not burst through
    // several frames to catch up. Re-anchor from the frame we just displayed
    // so the next desired frame is always current + 1 at a fresh 60 Hz slot.
    app.play_clock_epoch = now;
    app.play_clock_tick = 1;
    app.play_clock_start_frame = app.current_frame;
    app.cache_only_start_index = app.cache_only_index;
}

void PermitPendingProducerUploadBeforePresent(void* context)
{
    App* app = static_cast<App*>(context);
    if (!app || !app->permit_before_present || !app->stream.shared || app->pending_producer_frame < 0)
        return;

    RequestFrame(*app->stream.shared, app->pending_producer_frame);
    PermitProducerUploads(*app->stream.shared, 1);
    app->pending_producer_frame = -1;
}

void RebuildFrameSlotCache()
{
    if (!g_app)
        return;

    const int total = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
    if (g_app->frame_to_slot.size() != static_cast<size_t>(total))
    {
        g_app->frame_to_slot.assign(total, -1);
        g_app->frame_to_serial.assign(total, 0);
    }
    else
    {
        std::fill(g_app->frame_to_slot.begin(), g_app->frame_to_slot.end(), -1);
        std::fill(g_app->frame_to_serial.begin(), g_app->frame_to_serial.end(), 0);
    }

    const uint32_t slot_count = std::min<uint32_t>(g_app->snapshot.slot_count, dwab_stream::kMaxSlots);
    for (uint32_t i = 0; i < slot_count; ++i)
    {
        const auto& slot = g_app->snapshot.slots[i];
        if (!slot.ready || slot.frame_index < 0 || slot.frame_index >= total || !slot.shared_texture_name[0])
            continue;
        g_app->frame_to_slot[static_cast<size_t>(slot.frame_index)] = static_cast<int>(i);
        g_app->frame_to_serial[static_cast<size_t>(slot.frame_index)] = slot.upload_serial;
    }
}

int CachedReadySlotUnlocked(int frame)
{
    if (!g_app)
        return -1;
    const int total = static_cast<int>(g_app->frame_to_slot.size());
    if (frame < 0 || frame >= total)
        return -1;

    const int slot_index = g_app->frame_to_slot[static_cast<size_t>(frame)];
    if (slot_index < 0 || slot_index >= static_cast<int>(std::min<uint32_t>(g_app->snapshot.slot_count, dwab_stream::kMaxSlots)))
        return -1;

    const auto& slot = g_app->snapshot.slots[slot_index];
    if (!slot.ready || slot.frame_index != frame || slot.upload_serial != g_app->frame_to_serial[static_cast<size_t>(frame)] || !slot.shared_texture_name[0])
        return -1;
    return slot_index;
}

int CachedReadySlot(int frame)
{
    if (!g_app)
        return -1;
    std::lock_guard<std::mutex> lock(g_app->cache_mutex);
    return CachedReadySlotUnlocked(frame);
}

int CountCachedReadyRunway(int start_frame, int max_count)
{
    if (!g_app || max_count <= 0)
        return 0;

    std::lock_guard<std::mutex> lock(g_app->cache_mutex);
    const int total = std::max<int>(1, static_cast<int>(g_app->frame_to_slot.size()));
    int count = 0;
    for (; count < max_count; ++count)
    {
        const int frame = WrapFrame(start_frame + count, total);
        if (CachedReadySlotUnlocked(frame) < 0)
            break;
    }
    return count;
}

bool ReadLiveReadySlot(int slot_index, int frame, dwab_stream::SlotState& out_slot)
{
    if (!g_app || !g_app->stream.shared || slot_index < 0)
        return false;
    const auto* shared = g_app->stream.shared;
    const uint32_t slot_count = std::min<uint32_t>(shared->slot_count, dwab_stream::kMaxSlots);
    if (slot_index >= static_cast<int>(slot_count))
        return false;

    const uint64_t before = shared->present_serial;
    if ((before & 1ull) != 0)
        return false;

    const auto* live_slot = &shared->slots[slot_index];
    dwab_stream::SlotState slot = *live_slot;
    MemoryBarrier();
    const uint64_t after = shared->present_serial;
    if (before != after || (after & 1ull) != 0)
        return false;

    if (!slot.ready || slot.frame_index != frame || !slot.shared_texture_name[0])
        return false;
    out_slot = slot;
    return true;
}

void CacheLiveSlot(int slot_index, const dwab_stream::SlotState& slot)
{
    if (!g_app || slot_index < 0)
        return;
    std::lock_guard<std::mutex> lock(g_app->cache_mutex);
    const int total = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
    if (g_app->frame_to_slot.size() != static_cast<size_t>(total))
    {
        g_app->frame_to_slot.assign(total, -1);
        g_app->frame_to_serial.assign(total, 0);
    }

    if (slot_index < static_cast<int>(std::min<uint32_t>(g_app->snapshot.slot_count, dwab_stream::kMaxSlots)))
    {
        const int old_frame = g_app->snapshot.slots[slot_index].frame_index;
        if (old_frame >= 0 && old_frame < total &&
            g_app->frame_to_slot[static_cast<size_t>(old_frame)] == slot_index)
        {
            g_app->frame_to_slot[static_cast<size_t>(old_frame)] = -1;
            g_app->frame_to_serial[static_cast<size_t>(old_frame)] = 0;
        }
        g_app->snapshot.slots[slot_index] = slot;
    }

    if (slot.frame_index >= 0 && slot.frame_index < total)
    {
        g_app->frame_to_slot[static_cast<size_t>(slot.frame_index)] = slot_index;
        g_app->frame_to_serial[static_cast<size_t>(slot.frame_index)] = slot.upload_serial;
    }
}

int FindLiveReadySlotAndCache(int frame, dwab_stream::SlotState& out_slot, int timeout_ms)
{
    if (!g_app || !g_app->stream.shared)
        return -1;

    const auto started = std::chrono::steady_clock::now();
    const auto* shared = g_app->stream.shared;
    while (true)
    {
        const uint64_t before = shared->present_serial;
        if ((before & 1ull) == 0)
        {
            const uint32_t slot_count = std::min<uint32_t>(shared->slot_count, dwab_stream::kMaxSlots);
            int found_slot = -1;
            dwab_stream::SlotState found_state {};
            for (uint32_t i = 0; i < slot_count; ++i)
            {
                const auto slot = shared->slots[i];
                if (slot.ready && slot.frame_index == frame && slot.shared_texture_name[0])
                {
                    found_slot = static_cast<int>(i);
                    found_state = slot;
                    break;
                }
            }
            MemoryBarrier();
            const uint64_t after = shared->present_serial;
            if (before == after && (after & 1ull) == 0)
            {
                if (found_slot >= 0)
                {
                    out_slot = found_state;
                    CacheLiveSlot(found_slot, found_state);
                }
                return found_slot;
            }
        }

        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count() > timeout_ms)
        {
            return -1;
        }
        Sleep(0);
    }
}

bool RefreshSnapshotAndCache(int timeout_ms)
{
    if (!g_app || !g_app->stream.shared)
        return false;
    dwab_stream::SharedState snapshot {};
    if (!ReadStableSnapshot(g_app->stream.shared, snapshot, timeout_ms))
        return false;
    std::lock_guard<std::mutex> lock(g_app->cache_mutex);
    g_app->snapshot = snapshot;
    RebuildFrameSlotCache();
    return true;
}

void ServiceProducerAfterPresent(bool frame_was_ready, int producer_frame)
{
    if (!g_app || !g_app->stream.shared || g_app->options.cache_only)
        return;

    auto& shared = *g_app->stream.shared;
    const int total = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
    producer_frame = WrapFrame(producer_frame, total);
    RequestFrame(shared, producer_frame);
    const bool direct_storage_dds_mode =
        g_app->options.direct_storage_dds &&
        g_app->snapshot.texture_format == static_cast<uint32_t>(dwab_stream::TextureFormat::Bc6u);

    if (direct_storage_dds_mode)
    {
        RefreshSnapshotAndCache(0);
        const int active_window = std::max<int>(
            1,
            std::min<int>(total, std::max<int>(1, static_cast<int>(g_app->snapshot.active_window))));
        const int ready_runway = CountCachedReadyRunway(producer_frame, active_window);
        const int high_watermark = std::max<int>(
            1,
            active_window - 16);
        const int low_watermark = std::clamp<int>(
            std::max<int>(g_app->options.producer_runway, active_window - 96),
            1,
            high_watermark);
        SetProducerPaused(shared, false);
        ++g_app->producer_upload_tick;
        if ((g_app->producer_upload_tick % static_cast<uint64_t>(std::max(1, g_app->options.producer_upload_interval))) == 0)
        {
            if (ready_runway < high_watermark)
            {
                PermitProducerUploads(shared, 1u, 1u);
            }
        }
        return;
    }

    // Keep the producer off the present path. We only hand out upload permits
    // after the frame has already been queued for present, and only one at a
    // time, so DirectStorage/copy work cannot bunch up in front of vsync.
    SetProducerPaused(shared, false);
    ++g_app->producer_upload_tick;
    if ((g_app->producer_upload_tick % static_cast<uint64_t>(std::max(1, g_app->options.producer_upload_interval))) == 0)
        PermitProducerUploads(shared, frame_was_ready ? 1 : 2, 24);

    // Refresh the control-plane cache after present. The render loop consumes
    // this map without blocking or scanning live shared memory.
    RefreshSnapshotAndCache(0);
}

void SimpleProducerControlLoop(App* app)
{
    if (!app)
        return;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    uint64_t upload_tick = 0;
    auto next_cache_refresh = std::chrono::steady_clock::now();
    while (app->simple_control_running.load(std::memory_order_acquire))
    {
        if (!app->stream.shared)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= next_cache_refresh)
        {
            RefreshSnapshotAndCache(0);
            next_cache_refresh = now + std::chrono::milliseconds(8);
        }

        int total = 1;
        {
            std::lock_guard<std::mutex> lock(app->cache_mutex);
            total = std::max<int>(1, static_cast<int>(app->snapshot.frame_count));
        }
        const int anchor = WrapFrame(app->producer_anchor_frame.load(std::memory_order_relaxed), total);
        const int request_frame = WrapFrame(anchor + 1, total);
        RequestFrame(*app->stream.shared, request_frame);
        SetProducerPaused(*app->stream.shared, false);

        ++upload_tick;
        const int interval = std::max(1, app->options.producer_upload_interval);
        if ((upload_tick % static_cast<uint64_t>(interval)) == 0)
            PermitProducerUploads(*app->stream.shared, 2u, 4u);

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void StartSimpleProducerControl(App& app)
{
    if (app.simple_control_running.load(std::memory_order_acquire))
        return;
    app.producer_anchor_frame.store(app.current_frame, std::memory_order_relaxed);
    app.simple_control_running.store(true, std::memory_order_release);
    app.simple_control_thread = std::thread(SimpleProducerControlLoop, &app);
}

void StopSimpleProducerControl(App& app)
{
    app.simple_control_running.store(false, std::memory_order_release);
    if (app.simple_control_thread.joinable())
        app.simple_control_thread.join();
}

int PrebindSharedTextureSlots()
{
    if (!g_app || !g_app->stream.shared)
        return 0;

    dwab_stream::SharedState snapshot {};
    if (!ReadStableSnapshot(g_app->stream.shared, snapshot, 1000))
        return 0;

    const uint32_t slot_count = std::min<uint32_t>(snapshot.slot_count, dwab_stream::kMaxSlots);
    int bound = 0;
    for (uint32_t i = 0; i < slot_count; ++i)
    {
        const wchar_t* name = snapshot.slots[i].shared_texture_name;
        if (!name[0])
            continue;

        std::wstring error;
        if (!g_app->renderer.PrepareTextureSrv(i, name, error))
        {
            std::wcerr << L"slot prebind failed slot=" << i << L": " << error << L"\n";
            continue;
        }
        ++bound;
    }
    std::wcout << L"prebound shared texture slots=" << bound << L"/" << slot_count << L"\n";
    return bound;
}

void ProtectSlotForPlayback(int slot)
{
    if (!g_app || !g_app->stream.shared || slot < 0)
        return;
    const uint32_t index = g_app->protected_slot_cursor++ % dwab_stream::kProtectedSlots;
    g_app->stream.shared->protected_slots[index] = slot;
    MemoryBarrier();
}

bool ProtectAndValidateSlotForPlayback(int& slot, int frame, dwab_stream::SlotState& out_slot)
{
    if (!g_app || !g_app->stream.shared || slot < 0)
        return false;

    ProtectSlotForPlayback(slot);
    if (g_app->options.direct_storage_dds &&
        g_app->snapshot.texture_format == static_cast<uint32_t>(dwab_stream::TextureFormat::Bc6u))
    {
        (void)frame;
        (void)out_slot;
        return true;
    }

    if (ReadLiveReadySlot(slot, frame, out_slot))
    {
        CacheLiveSlot(slot, out_slot);
        return true;
    }

    RefreshSnapshotAndCache(0);
    const int refreshed_slot = CachedReadySlot(frame);
    if (refreshed_slot < 0)
        return false;

    slot = refreshed_slot;
    ProtectSlotForPlayback(slot);
    if (!ReadLiveReadySlot(slot, frame, out_slot))
        return false;

    CacheLiveSlot(slot, out_slot);
    return true;
}

bool RenderCachedFrameSlot(int frame, int slot, bool held = false, double lookup_ms = 0.0)
{
    if (!g_app || !g_app->stream.shared)
        return false;
    if (slot < 0)
    {
        ++g_app->misses;
        g_app->present_stats.Record(frame, false, 0.0, 1000.0 / static_cast<double>(std::max(1, g_app->options.fps)), g_app->stream.shared, g_app->last_wait_latency_ms, lookup_ms, 0.0, held, {}, g_app->last_service_ms);
        return false;
    }

    LARGE_INTEGER render_started {};
    LARGE_INTEGER render_finished {};
    QueryPerformanceCounter(&render_started);

    std::wstring error;
    double present_ms = 0.0;
    RenderBreakdown breakdown {};
    dwab_stream::SlotState live_slot {};
    if (!ProtectAndValidateSlotForPlayback(slot, frame, live_slot))
    {
        ++g_app->misses;
        QueryPerformanceCounter(&render_finished);
        const double render_ms = g_app->present_stats.TicksToMs(render_finished.QuadPart - render_started.QuadPart);
        g_app->present_stats.Record(frame, false, 0.0, 1000.0 / static_cast<double>(std::max(1, g_app->options.fps)), g_app->stream.shared, g_app->last_wait_latency_ms, lookup_ms, render_ms, held, breakdown, g_app->last_service_ms);
        return false;
    }
    const uint32_t render_slot = static_cast<uint32_t>(slot);
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t visible_width = 0;
    uint32_t visible_height = 0;
    int total_frames = 1;
    {
        std::lock_guard<std::mutex> lock(g_app->cache_mutex);
        width = g_app->snapshot.width;
        height = g_app->snapshot.height;
        visible_width = VisibleWidth(g_app->snapshot);
        visible_height = VisibleHeight(g_app->snapshot);
        total_frames = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
    }
    const bool render_ok = g_app->renderer.RenderCachedSlot(
        render_slot,
        width,
        height,
        visible_width,
        visible_height,
        g_app->options.sync_interval,
        present_ms,
        &breakdown,
        error);

    QueryPerformanceCounter(&render_finished);
    const double render_ms = g_app->present_stats.TicksToMs(render_finished.QuadPart - render_started.QuadPart);
    if (!render_ok)
    {
        ++g_app->misses;
        g_app->present_stats.Record(frame, false, 0.0, 1000.0 / static_cast<double>(std::max(1, g_app->options.fps)), g_app->stream.shared, g_app->last_wait_latency_ms, lookup_ms, render_ms, held, breakdown, g_app->last_service_ms);
        std::wcerr << L"cached render failed frame=" << frame << L" slot=" << slot << L": " << error << L"\n";
        return false;
    }

    g_app->current_frame = frame;
    if (breakdown.signal_value != 0 && render_slot < dwab_stream::kMaxSlots)
    {
        g_app->stream.shared->slot_present_fence_values[render_slot] = breakdown.signal_value;
        MemoryBarrier();
    }
    g_app->present_stats.Record(
        frame,
        true,
        present_ms,
        1000.0 / static_cast<double>(std::max(1, g_app->options.fps)),
        g_app->stream.shared,
        g_app->last_wait_latency_ms,
        lookup_ms,
        render_ms,
        held,
        breakdown,
        g_app->last_service_ms,
        g_app->playing && !held,
        total_frames);
    return true;
}

bool RenderFrame(int frame, bool update_stream_request = true, bool held = false)
{
    if (!g_app || !g_app->stream.shared)
        return false;

    LARGE_INTEGER lookup_started {};
    LARGE_INTEGER render_started {};
    LARGE_INTEGER render_finished {};
    QueryPerformanceCounter(&lookup_started);
    if (update_stream_request)
        RequestFrame(*g_app->stream.shared, frame);
    int slot = CachedReadySlot(frame);
    dwab_stream::SlotState slot_state {};
    if (slot >= 0 && !ReadLiveReadySlot(slot, frame, slot_state))
        slot = -1;
    if (slot < 0)
    {
        slot = FindLiveReadySlotAndCache(frame, slot_state, 1);
        if (slot < 0)
        {
            RefreshSnapshotAndCache(0);
            slot = CachedReadySlot(frame);
            if (slot >= 0 && !ReadLiveReadySlot(slot, frame, slot_state))
                slot = -1;
        }
    }
    if (slot < 0)
    {
        ++g_app->misses;
        LARGE_INTEGER miss_time {};
        QueryPerformanceCounter(&miss_time);
        const double lookup_ms = g_app->present_stats.TicksToMs(miss_time.QuadPart - lookup_started.QuadPart);
        g_app->present_stats.Record(frame, false, 0.0, 1000.0 / static_cast<double>(std::max(1, g_app->options.fps)), g_app->stream.shared, g_app->last_wait_latency_ms, lookup_ms, 0.0, false, {}, g_app->last_service_ms);
        return false;
    }

    std::wstring error;
    double present_ms = 0.0;
    RenderBreakdown breakdown {};
    if (!ProtectAndValidateSlotForPlayback(slot, frame, slot_state))
    {
        ++g_app->misses;
        LARGE_INTEGER miss_time {};
        QueryPerformanceCounter(&miss_time);
        const double lookup_ms = g_app->present_stats.TicksToMs(miss_time.QuadPart - lookup_started.QuadPart);
        g_app->present_stats.Record(frame, false, 0.0, 1000.0 / static_cast<double>(std::max(1, g_app->options.fps)), g_app->stream.shared, g_app->last_wait_latency_ms, lookup_ms, 0.0, held, {}, g_app->last_service_ms);
        return false;
    }
    QueryPerformanceCounter(&render_started);
    const uint32_t render_slot = static_cast<uint32_t>(slot);
    bool render_ok = false;
    if (g_app->renderer.HasCachedSlot(render_slot))
    {
        render_ok = g_app->renderer.RenderCachedSlot(
            render_slot,
            g_app->snapshot.width,
            g_app->snapshot.height,
            VisibleWidth(g_app->snapshot),
            VisibleHeight(g_app->snapshot),
            g_app->options.sync_interval,
            present_ms,
            &breakdown,
            error);
    }
    else
    {
        render_ok = g_app->renderer.RenderTexture(
            render_slot,
            slot_state.shared_texture_name,
            g_app->snapshot.width,
            g_app->snapshot.height,
            VisibleWidth(g_app->snapshot),
            VisibleHeight(g_app->snapshot),
            g_app->options.sync_interval,
            present_ms,
            &breakdown,
            error);
    }
    if (!render_ok)
    {
        ++g_app->misses;
        QueryPerformanceCounter(&render_finished);
        const double lookup_ms = g_app->present_stats.TicksToMs(render_started.QuadPart - lookup_started.QuadPart);
        const double render_ms = g_app->present_stats.TicksToMs(render_finished.QuadPart - render_started.QuadPart);
        g_app->present_stats.Record(frame, false, 0.0, 1000.0 / static_cast<double>(std::max(1, g_app->options.fps)), g_app->stream.shared, g_app->last_wait_latency_ms, lookup_ms, render_ms, false, {}, g_app->last_service_ms);
        std::wcerr << L"render failed frame=" << frame << L": " << error << L"\n";
        return false;
    }

    QueryPerformanceCounter(&render_finished);
    const double lookup_ms = g_app->present_stats.TicksToMs(render_started.QuadPart - lookup_started.QuadPart);
    const double render_ms = g_app->present_stats.TicksToMs(render_finished.QuadPart - render_started.QuadPart);
    g_app->current_frame = frame;
    if (breakdown.signal_value != 0 && static_cast<uint32_t>(slot) < dwab_stream::kMaxSlots)
    {
        g_app->stream.shared->slot_present_fence_values[static_cast<uint32_t>(slot)] = breakdown.signal_value;
        MemoryBarrier();
    }
    g_app->present_stats.Record(
        frame,
        true,
        present_ms,
        1000.0 / static_cast<double>(std::max(1, g_app->options.fps)),
        g_app->stream.shared,
        g_app->last_wait_latency_ms,
        lookup_ms,
        render_ms,
        held,
        breakdown,
        g_app->last_service_ms,
        g_app->playing && !held,
        std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count)));
    return true;
}

int BuildCacheOnlyPlaybackCache()
{
    if (!g_app || !g_app->stream.shared)
        return 0;

    RefreshSnapshotAndCache(1000);
    g_app->cache_only_frames.clear();
    g_app->cache_only_index = 0;

    const int total = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
    const int max_run = std::min<int>(
        total,
        std::max<int>(1, std::min<uint32_t>(g_app->snapshot.slot_count, dwab_stream::kMaxSlots)));
    for (int offset = 0; offset < max_run; ++offset)
    {
        const int frame = WrapFrame(g_app->current_frame + offset, total);
        const int slot = CachedReadySlot(frame);
        if (slot < 0)
            break;

        dwab_stream::SlotState slot_state {};
        if (!ReadLiveReadySlot(slot, frame, slot_state))
            break;

        std::wstring error;
        if (!g_app->renderer.PrepareTextureSrv(static_cast<uint32_t>(slot), slot_state.shared_texture_name, error))
        {
            std::wcerr << L"cache prebind failed frame=" << frame << L" slot=" << slot << L": " << error << L"\n";
            break;
        }

        g_app->cache_only_frames.push_back(CachedPlaybackFrame { frame, slot, slot_state });
    }

    std::wcout << L"cache-only runway frames=" << g_app->cache_only_frames.size()
               << L" startFrame=" << g_app->current_frame
               << L" resident=" << g_app->snapshot.resident_count
               << L" slots=" << g_app->snapshot.slot_count
               << L"\n";
    return static_cast<int>(g_app->cache_only_frames.size());
}

bool RenderCacheOnlyFrame(size_t cache_index, bool held = false)
{
    if (!g_app || cache_index >= g_app->cache_only_frames.size())
        return false;

    const CachedPlaybackFrame& cached = g_app->cache_only_frames[cache_index];
    LARGE_INTEGER render_started {};
    LARGE_INTEGER render_finished {};
    QueryPerformanceCounter(&render_started);

    std::wstring error;
    double present_ms = 0.0;
    RenderBreakdown breakdown {};
    const bool ok = g_app->renderer.RenderCachedSlot(
        static_cast<uint32_t>(cached.slot),
        g_app->snapshot.width,
        g_app->snapshot.height,
        VisibleWidth(g_app->snapshot),
        VisibleHeight(g_app->snapshot),
        g_app->options.sync_interval,
        present_ms,
        &breakdown,
        error);

    QueryPerformanceCounter(&render_finished);
    const double render_ms = g_app->present_stats.TicksToMs(render_finished.QuadPart - render_started.QuadPart);
    if (!ok)
    {
        ++g_app->misses;
        g_app->present_stats.Record(cached.frame, false, 0.0, 1000.0 / static_cast<double>(std::max(1, g_app->options.fps)), &g_app->snapshot, 0.0, 0.0, render_ms, held, breakdown);
        std::wcerr << L"cache-only render failed frame=" << cached.frame << L" slot=" << cached.slot << L": " << error << L"\n";
        return false;
    }

    g_app->current_frame = cached.frame;
    if (breakdown.signal_value != 0 && cached.slot >= 0 && static_cast<uint32_t>(cached.slot) < dwab_stream::kMaxSlots)
    {
        g_app->stream.shared->slot_present_fence_values[static_cast<uint32_t>(cached.slot)] = breakdown.signal_value;
        MemoryBarrier();
    }
    g_app->present_stats.Record(
        cached.frame,
        true,
        present_ms,
        1000.0 / static_cast<double>(std::max(1, g_app->options.fps)),
        &g_app->snapshot,
        0.0,
        0.0,
        render_ms,
        held,
        breakdown,
        0.0,
        g_app->playing && !held,
        std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count)));
    return true;
}

void RenderCurrentFrame()
{
    if (!g_app)
        return;
    if (g_app->options.cache_only && !g_app->cache_only_frames.empty())
    {
        RenderCacheOnlyFrame(g_app->cache_only_index);
        return;
    }
    RenderFrame(g_app->current_frame);
}

void UpdateTitle(HWND hwnd)
{
    if (!g_app)
        return;
    std::wstringstream title;
    title << L"D3D12 Sidecar Minimal Player  frame " << g_app->current_frame
          << L"  " << (g_app->playing ? L"playing" : L"paused")
          << L"  fps " << static_cast<int>(g_app->present_stats.measured_fps + 0.5)
          << L"  pdrops " << g_app->present_stats.slow_frames
          << L"  vdrops " << g_app->present_stats.visual_drop_frames
          << L"  seq " << g_app->present_stats.sequence_drop_frames
          << L"  ddrops " << g_app->present_stats.display_drop_frames
          << L"  jitter " << g_app->present_stats.jitter_frames
          << L"  max " << static_cast<int>(g_app->present_stats.max_frame_ms + 0.5) << L"ms"
          << L"  fmt " << TextureFormatName(g_app->snapshot.texture_format)
          << L"  view " << DisplayTransformName(g_app->options.display_transform)
          << L"  resident " << g_app->snapshot.resident_count << L"/" << g_app->snapshot.active_window
          << L"  held " << g_app->present_stats.held_frames
          << L"  misses " << g_app->misses
          << L"  underruns " << g_app->underruns;
    SetWindowTextW(hwnd, title.str().c_str());
}

void WritePresentLog()
{
    if (!g_app || g_app->options.present_log_path.empty())
        return;

    std::ofstream log(g_app->options.present_log_path, std::ios::binary);
    if (!log)
        return;
    log << "sample,frame,presentMs,frameMs,visualDrop,cadenceJitter,sequenceDrop,hardDrop,displayDrop,miss,held,resident,ramCached,ramLead,uploads,prepares,prepareMs,uploadMs,waitLatencyMs,serviceMs,lookupMs,renderMs,bindMs,waitBackbufferMs,encodeMs,executeMs,signalMs,mediaValid,mediaPresentCount,mediaPresentRefreshCount,mediaSyncRefreshCount,mediaRefreshDelta\n";
    for (size_t i = 0; i < g_app->present_stats.samples.size(); ++i)
    {
        const auto& sample = g_app->present_stats.samples[i];
        log << i << ','
            << sample.frame << ','
            << sample.present_ms << ','
            << sample.frame_ms << ','
            << sample.visual_drop << ','
            << sample.cadence_jitter << ','
            << sample.sequence_drop << ','
            << sample.hard_drop << ','
            << sample.display_drop << ','
            << sample.miss << ','
            << sample.held << ','
            << sample.resident << ','
            << sample.ram_cached << ','
            << sample.ram_cached_lead << ','
            << sample.uploads << ','
            << sample.prepares << ','
            << sample.prepare_ms << ','
            << sample.upload_ms << ','
            << sample.wait_latency_ms << ','
            << sample.service_ms << ','
            << sample.lookup_ms << ','
            << sample.render_ms << ','
            << sample.bind_ms << ','
            << sample.wait_backbuffer_ms << ','
            << sample.encode_ms << ','
            << sample.execute_ms << ','
            << sample.signal_ms << ','
            << sample.media_valid << ','
            << sample.media_present_count << ','
            << sample.media_present_refresh_count << ','
            << sample.media_sync_refresh_count << ','
            << sample.media_refresh_delta << '\n';
    }
}

void PrintPresentSummary()
{
    if (!g_app)
        return;
    std::wcout << L"summary frames=" << g_app->present_stats.frames
               << L" pdrops=" << g_app->present_stats.slow_frames
               << L" vdrops=" << g_app->present_stats.visual_drop_frames
               << L" seqdrops=" << g_app->present_stats.sequence_drop_frames
               << L" ddrops=" << g_app->present_stats.display_drop_frames
               << L" dstats=" << g_app->present_stats.display_stat_frames
               << L" hdrops=" << g_app->present_stats.hard_drop_frames
               << L" jitter=" << g_app->present_stats.jitter_frames
               << L" held=" << g_app->present_stats.held_frames
               << L" misses=" << g_app->present_stats.missed_frames
               << L" underruns=" << g_app->underruns
               << L" maxFrameMs=" << g_app->present_stats.max_frame_ms
               << L"\n";
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg)
    {
    case WM_KEYDOWN:
        if (!g_app)
            return 0;
        if (wparam == VK_ESCAPE)
        {
            g_app->quit = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (wparam == VK_SPACE)
        {
            g_app->playing = !g_app->playing;
            ResetPlaybackClock(*g_app);
            return 0;
        }
        if (wparam == 'D')
        {
            ToggleDebugOverlay(hwnd);
            return 0;
        }
        if (wparam == 'R')
        {
            g_app->canvas_rotation_quarters = (g_app->canvas_rotation_quarters + 1) & 3;
            g_app->renderer.SetCanvasRotationQuarters(g_app->canvas_rotation_quarters);
            if (!g_app->playing)
                RenderCurrentFrame();
            return 0;
        }
        if (wparam == VK_RIGHT)
        {
            if (g_app->options.cache_only && !g_app->cache_only_frames.empty())
            {
                g_app->cache_only_index = (g_app->cache_only_index + 1) % g_app->cache_only_frames.size();
                RenderCacheOnlyFrame(g_app->cache_only_index);
                ResetPlaybackClock(*g_app);
                return 0;
            }
            const int total = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
            RenderFrame(WrapFrame(g_app->current_frame + 1, total));
            ResetPlaybackClock(*g_app);
            return 0;
        }
        if (wparam == VK_LEFT)
        {
            if (g_app->options.cache_only && !g_app->cache_only_frames.empty())
            {
                g_app->cache_only_index = (g_app->cache_only_index + g_app->cache_only_frames.size() - 1) % g_app->cache_only_frames.size();
                RenderCacheOnlyFrame(g_app->cache_only_index);
                ResetPlaybackClock(*g_app);
                return 0;
            }
            const int total = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
            RenderFrame(WrapFrame(g_app->current_frame - 1, total));
            ResetPlaybackClock(*g_app);
            return 0;
        }
        return 0;

    case WM_SIZE:
        if (g_app && g_app->renderer.IsReady() && wparam != SIZE_MINIMIZED)
        {
            std::wstring error;
            if (!g_app->renderer.Resize(error))
                std::wcerr << L"resize failed: " << error << L"\n";
            else if (!g_app->playing)
                RenderCurrentFrame();
        }
        return 0;

    case WM_DESTROY:
        if (g_app)
            g_app->quit = true;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}
}

int wmain(int argc, wchar_t** argv)
{
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    DWORD avrt_task_index = 0;
    HANDLE avrt_handle = AvSetMmThreadCharacteristicsW(L"Playback", &avrt_task_index);
    if (avrt_handle)
        AvSetMmThreadPriority(avrt_handle, AVRT_PRIORITY_HIGH);

    App app;
    g_app = &app;
    if (!ParseOptions(argc, argv, app.options))
        return 1;
    ApplyDirectStorageDdsSizing(app.options);
    app.present_stats.Initialize(!app.options.present_log_path.empty());
    std::wstring error;
    const std::wstring stream_name = app.options.launch_sidecar
        ? MakeUniqueLaunchStreamName(app.options.stream_leaf)
        : NormalizeStreamName(app.options.stream_leaf);
    if (app.options.launch_sidecar)
    {
        if (!LaunchSidecar(app.options, stream_name, app.sidecar, error))
        {
            std::wcerr << error << L"\n";
            return 2;
        }
        std::wcout << L"launched sidecar pid=" << GetProcessId(app.sidecar.process) << L"\n";
    }

    if (!OpenSharedStream(stream_name, 15000, app.stream, error))
    {
        std::wcerr << error << L"\n";
        return 3;
    }

    RequestFrame(*app.stream.shared, 0);
    RefreshSnapshotAndCache(1000);
    const bool direct_storage_dds_mode =
        app.options.direct_storage_dds &&
        app.snapshot.texture_format == static_cast<uint32_t>(dwab_stream::TextureFormat::Bc6u);
    const int warmup_target = direct_storage_dds_mode
        ? std::min<int>({
            std::max<int>(1, static_cast<int>(app.snapshot.frame_count)),
            std::max<int>(1, static_cast<int>(app.snapshot.active_window)),
            dwab_stream_sizing::kDirectStorageDdsWarmupFrames })
        : AdaptiveWarmupTarget(app.snapshot, app.options.fps);
    if (app.options.producer_runway < 0)
        app.options.producer_runway = AutoProducerRunway(app.snapshot, app.options.fps);
    const int base_warmup_timeout_ms = app.options.warmup_ms < 0
        ? (direct_storage_dds_mode
            ? dwab_stream_sizing::kDirectStorageDdsWarmupTimeoutMs
            : AutoWarmupTimeoutMs(app.snapshot, warmup_target, app.options.fps))
        : app.options.warmup_ms;
    const bool wants_ram_warmup =
        !direct_storage_dds_mode &&
        app.options.hybrid_cache &&
        app.snapshot.texture_format == static_cast<uint32_t>(dwab_stream::TextureFormat::Bc6u) &&
        static_cast<int>(app.snapshot.frame_count) > warmup_target;
    const int ram_warmup_target = wants_ram_warmup
        ? std::min<int>(warmup_target, static_cast<int>(app.snapshot.frame_count) - warmup_target)
        : 0;
    const int warmup_timeout_ms = base_warmup_timeout_ms +
        (ram_warmup_target > 0 && app.options.warmup_ms < 0
            ? AutoWarmupTimeoutMs(app.snapshot, ram_warmup_target, app.options.fps)
            : 0);
    std::wcout << L"dynamic playback sizing warmupFrames=" << warmup_target
               << L" ramWarmupFrames=" << ram_warmup_target
               << L" activeWindow=" << app.snapshot.active_window
               << L" producerRunway=" << app.options.producer_runway
               << L" producerUploadInterval=" << app.options.producer_upload_interval
               << L" submitLeadMs=" << app.options.submit_lead_ms
               << L" warmupTimeoutMs=" << warmup_timeout_ms
               << L" vramBudgetPercent=" << app.options.vram_budget_percent
               << L" hybridCache=" << (app.options.hybrid_cache ? L"true" : L"false")
               << L" ramCacheWindow=" << app.options.ram_cache_window
               << L" ramCacheBudgetPercent=" << app.options.ram_cache_budget_percent
               << L" displayTransform=\"" << DisplayTransformName(app.options.display_transform) << L"\""
               << L" frameMiB=" << (dwab_stream_sizing::EstimateResidentTextureBytes(
                    static_cast<int>(app.snapshot.width),
                    static_cast<int>(app.snapshot.height),
                    app.snapshot.texture_format == static_cast<uint32_t>(dwab_stream::TextureFormat::Rgba16Float)
                        ? dwab_stream::TextureFormat::Rgba16Float
                        : dwab_stream::TextureFormat::Bc6u) / dwab_stream_sizing::kMiB)
               << L"\n";

    WNDCLASSW wc {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DWAB_D3D12_STREAM_PLAYER";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    DWORD window_style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    int window_x = CW_USEDEFAULT;
    int window_y = CW_USEDEFAULT;
    int window_width = 1280;
    int window_height = 720;
    if (app.options.fullscreen)
    {
        MONITORINFO monitor_info {};
        monitor_info.cbSize = sizeof(monitor_info);
        HMONITOR monitor = MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        if (GetMonitorInfoW(monitor, &monitor_info))
        {
            window_style = WS_POPUP | WS_VISIBLE;
            window_x = monitor_info.rcMonitor.left;
            window_y = monitor_info.rcMonitor.top;
            window_width = monitor_info.rcMonitor.right - monitor_info.rcMonitor.left;
            window_height = monitor_info.rcMonitor.bottom - monitor_info.rcMonitor.top;
        }
    }

    HWND hwnd = CreateWindowExW(
        app.options.fullscreen ? WS_EX_TOPMOST : 0,
        wc.lpszClassName,
        L"D3D12 Sidecar Minimal Player",
        window_style,
        window_x,
        window_y,
        window_width,
        window_height,
        nullptr,
        nullptr,
        wc.hInstance,
        nullptr);
    if (!hwnd)
    {
        std::wcerr << L"CreateWindowExW failed.\n";
        return 4;
    }

    if (!app.renderer.Initialize(
            hwnd,
            app.options.backbuffer_count,
            app.options.frame_latency,
            app.options.present_duration,
            app.options.exclusive,
            app.options.display_transform,
            error))
    {
        std::wcerr << error << L"\n";
        return 5;
    }
    app.renderer.SetCollectDxgiStats(app.options.dxgi_stats);
    if (app.options.debug_overlay)
        ToggleDebugOverlay(hwnd);
    app.renderer.SetBeforePresentCallback(nullptr, nullptr);
    const std::wstring present_fence_name = MakePresentFenceName();
    if (!app.renderer.SharePresentFence(present_fence_name, error))
    {
        std::wcerr << L"present fence share failed: " << error << L"\n";
    }
    else
    {
        CopyWideTruncated(app.stream.shared->present_fence_name, dwab_stream::kMaxNameChars, present_fence_name);
        MemoryBarrier();
        std::wcout << L"shared player present fence=" << present_fence_name << L"\n";
    }

    MSG msg {};
    auto next_title = std::chrono::steady_clock::now();
    auto next_warmup_preview = std::chrono::steady_clock::now();
    const auto warmup_started = std::chrono::steady_clock::now();
    while (!app.quit && std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - warmup_started).count() < warmup_timeout_ms)
    {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        RefreshSnapshotAndCache(50);
        const int ready_count = CountContiguousReady(app.snapshot, 0, warmup_target);
        const int ram_ready_count = static_cast<int>(app.snapshot.ram_cached_lead);
        const auto now = std::chrono::steady_clock::now();
        if (ready_count >= warmup_target && ram_ready_count >= ram_warmup_target)
            break;

        if (now >= next_warmup_preview && CachedReadySlot(app.current_frame) >= 0)
        {
            RenderCurrentFrame();
            next_warmup_preview = now + std::chrono::milliseconds(250);
        }
        if (app.options.update_title && now >= next_title)
        {
            UpdateTitle(hwnd);
            next_title = now + std::chrono::seconds(1);
        }
        UpdateDebugOverlay();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    RefreshSnapshotAndCache(1000);
    PrebindSharedTextureSlots();
    if (app.quit)
    {
        DestroyDebugOverlay();
        app.renderer.Shutdown();
        if (app.sidecar.process)
            TerminateProcess(app.sidecar.process, 0);
        if (avrt_handle)
            AvRevertMmThreadCharacteristics(avrt_handle);
        timeEndPeriod(1);
        return 0;
    }

    if (app.options.cache_only)
    {
        const int cached_frames = BuildCacheOnlyPlaybackCache();
        if (cached_frames <= 0)
        {
            std::wcerr << L"cache-only mode has no contiguous resident frames to play.\n";
            DestroyDebugOverlay();
            app.renderer.Shutdown();
            if (app.sidecar.process)
                TerminateProcess(app.sidecar.process, 0);
            if (avrt_handle)
                AvRevertMmThreadCharacteristics(avrt_handle);
            timeEndPeriod(1);
            return 6;
        }
        if (app.sidecar.process)
        {
            TerminateProcess(app.sidecar.process, 0);
            WaitForSingleObject(app.sidecar.process, 2000);
            std::wcout << L"cache-only sidecar stopped after prebinding immutable texture cache\n";
        }
    }

    if (!direct_storage_dds_mode && !app.options.cache_only && app.stream.shared && app.options.producer_runway > 0)
    {
        const int ready_runway = CountContiguousReady(app.snapshot, app.current_frame, app.options.producer_runway + 1);
        SetProducerPaused(*app.stream.shared, ready_runway > app.options.producer_runway);
    }
    RenderCurrentFrame();
    const bool simple_async_playback = direct_storage_dds_mode && !app.options.cache_only;
    if (simple_async_playback)
        StartSimpleProducerControl(app);
    app.present_stats.Initialize(!app.options.present_log_path.empty());
    next_title = std::chrono::steady_clock::now();
    auto next_snapshot = std::chrono::steady_clock::now();
    const auto frame_duration = PlaybackFrameDuration(app.options.fps);

    while (!app.quit)
    {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        const auto now = std::chrono::steady_clock::now();
        if (!app.playing && now >= next_snapshot)
        {
            RefreshSnapshotAndCache(0);
            next_snapshot = now + std::chrono::milliseconds(100);
        }

        if (app.playing)
        {
            if (simple_async_playback)
            {
                if (app.options.wait_frame_latency && app.last_presented)
                {
                    LARGE_INTEGER wait_started {};
                    LARGE_INTEGER wait_finished {};
                    QueryPerformanceCounter(&wait_started);
                    app.renderer.WaitForFrameLatency();
                    QueryPerformanceCounter(&wait_finished);
                    app.last_wait_latency_ms = app.present_stats.TicksToMs(wait_finished.QuadPart - wait_started.QuadPart);
                }
                else
                {
                    app.last_wait_latency_ms = 0.0;
                }

                int total = 1;
                {
                    std::lock_guard<std::mutex> lock(app.cache_mutex);
                    total = std::max<int>(1, static_cast<int>(app.snapshot.frame_count));
                }
                const int next_frame = WrapFrame(app.current_frame + 1, total);
                int next_slot = CachedReadySlot(next_frame);
                bool next_ready = next_slot >= 0;
                if (!next_ready)
                {
                    RefreshSnapshotAndCache(0);
                    next_slot = CachedReadySlot(next_frame);
                    next_ready = next_slot >= 0;
                }

                const int frame_to_render = next_ready ? next_frame : app.current_frame;
                int render_slot = next_ready ? next_slot : CachedReadySlot(app.current_frame);
                if (render_slot < 0)
                {
                    RefreshSnapshotAndCache(0);
                    render_slot = CachedReadySlot(frame_to_render);
                }

                app.last_service_ms = 0.0;
                app.last_presented = RenderCachedFrameSlot(frame_to_render, render_slot, !next_ready, 0.0);
                if (app.last_presented)
                {
                    app.producer_anchor_frame.store(frame_to_render, std::memory_order_relaxed);
                    if (!next_ready)
                        ++app.underruns;
                }
                else
                {
                    ++app.underruns;
                    app.producer_anchor_frame.store(app.current_frame, std::memory_order_relaxed);
                    Sleep(0);
                }
            }
            else
            {
            EnsurePlaybackClock(app);
            const auto next_present_time = PlaybackTickDeadline(app, frame_duration);

            if (app.options.cache_only && !app.cache_only_frames.empty())
            {
                if (app.options.software_pace)
                {
                    LARGE_INTEGER wait_started {};
                    LARGE_INTEGER wait_finished {};
                    QueryPerformanceCounter(&wait_started);
                    const auto submit_deadline =
                        next_present_time - std::chrono::milliseconds(app.options.submit_lead_ms);
                    WaitForPlaybackDeadline(submit_deadline);
                    QueryPerformanceCounter(&wait_finished);
                    app.last_wait_latency_ms = app.present_stats.TicksToMs(wait_finished.QuadPart - wait_started.QuadPart);
                }
                else if (app.options.wait_frame_latency && app.last_presented)
                {
                    LARGE_INTEGER wait_started {};
                    LARGE_INTEGER wait_finished {};
                    QueryPerformanceCounter(&wait_started);
                    app.renderer.WaitForFrameLatency();
                    QueryPerformanceCounter(&wait_finished);
                    app.last_wait_latency_ms = app.present_stats.TicksToMs(wait_finished.QuadPart - wait_started.QuadPart);
                }
                else
                {
                    app.last_wait_latency_ms = 0.0;
                }

                app.cache_only_index = (app.cache_only_index + 1) % app.cache_only_frames.size();
                app.last_presented = RenderCacheOnlyFrame(app.cache_only_index);
                if (!app.last_presented)
                {
                    ++app.underruns;
                    Sleep(0);
                }
                AdvancePlaybackClock(app);
                RephasePlaybackClockIfBehind(app, frame_duration, app.options.submit_lead_ms);
            }
            else if (simple_async_playback)
            {
                app.last_wait_latency_ms = 0.0;
                int total = 1;
                {
                    std::lock_guard<std::mutex> lock(app.cache_mutex);
                    total = std::max<int>(1, static_cast<int>(app.snapshot.frame_count));
                }
                const int next_frame = WrapFrame(app.current_frame + 1, total);
                const int next_slot = CachedReadySlot(next_frame);
                const bool next_ready = next_slot >= 0;
                const int frame_to_render = next_ready ? next_frame : app.current_frame;
                const int render_slot = next_ready ? next_slot : CachedReadySlot(app.current_frame);

                app.last_presented = RenderCachedFrameSlot(frame_to_render, render_slot, !next_ready, 0.0);
                if (next_ready && app.last_presented)
                {
                    app.producer_anchor_frame.store(next_frame, std::memory_order_relaxed);
                    AdvancePlaybackClock(app);
                }
                else
                {
                    ++app.underruns;
                    app.producer_anchor_frame.store(app.current_frame, std::memory_order_relaxed);
                    DeferPlaybackClock(app, frame_duration);
                    if (!app.last_presented)
                        Sleep(0);
                }
            }
            else
            {
                const int total = std::max<int>(1, static_cast<int>(app.snapshot.frame_count));
                const int next_frame = WrapFrame(app.current_frame + 1, total);

                if (app.options.software_pace)
                {
                    LARGE_INTEGER wait_started {};
                    LARGE_INTEGER wait_finished {};
                    QueryPerformanceCounter(&wait_started);
                    const auto submit_deadline =
                        next_present_time - std::chrono::milliseconds(app.options.submit_lead_ms);
                    WaitForPlaybackDeadline(submit_deadline);
                    QueryPerformanceCounter(&wait_finished);
                    app.last_wait_latency_ms = app.present_stats.TicksToMs(wait_finished.QuadPart - wait_started.QuadPart);
                }
                else if (app.options.wait_frame_latency && app.last_presented)
                {
                    LARGE_INTEGER wait_started {};
                    LARGE_INTEGER wait_finished {};
                    QueryPerformanceCounter(&wait_started);
                    app.renderer.WaitForFrameLatency();
                    QueryPerformanceCounter(&wait_finished);
                    app.last_wait_latency_ms = app.present_stats.TicksToMs(wait_finished.QuadPart - wait_started.QuadPart);
                }
                else
                {
                    app.last_wait_latency_ms = 0.0;
                }

                LARGE_INTEGER lookup_started {};
                LARGE_INTEGER lookup_finished {};
                QueryPerformanceCounter(&lookup_started);
                int next_slot = CachedReadySlot(next_frame);
                bool next_ready = next_slot >= 0;
                if (!next_ready)
                {
                    RefreshSnapshotAndCache(0);
                    next_slot = CachedReadySlot(next_frame);
                    next_ready = next_slot >= 0;
                }
                QueryPerformanceCounter(&lookup_finished);
                const double lookup_ms = app.present_stats.TicksToMs(lookup_finished.QuadPart - lookup_started.QuadPart);
                const int frame_to_render = next_ready ? next_frame : app.current_frame;
                const int render_slot = next_ready ? next_slot : CachedReadySlot(app.current_frame);
                app.pending_producer_frame = -1;
                app.last_presented = RenderCachedFrameSlot(frame_to_render, render_slot, !next_ready, lookup_ms);
                if (!next_ready)
                    ++app.underruns;
                if (!app.last_presented)
                {
                    ++app.underruns;
                    app.pending_producer_frame = -1;
                    Sleep(0);
                }
                LARGE_INTEGER service_started {};
                LARGE_INTEGER service_finished {};
                QueryPerformanceCounter(&service_started);
                ServiceProducerAfterPresent(next_ready && app.last_presented, next_frame);
                QueryPerformanceCounter(&service_finished);
                app.last_service_ms = app.present_stats.TicksToMs(service_finished.QuadPart - service_started.QuadPart);
                if (next_ready && app.last_presented)
                {
                    AdvancePlaybackClock(app);
                    RephasePlaybackClockIfBehind(app, frame_duration, app.options.submit_lead_ms);
                }
                else
                    DeferPlaybackClock(app, frame_duration);
            }
            }
        }
        else
        {
            ResetPlaybackClock(app);
            Sleep(0);
        }

        if (app.options.run_frames > 0 && app.present_stats.frames >= app.options.run_frames)
        {
            app.quit = true;
            break;
        }

        if (app.options.update_title && now >= next_title)
        {
            UpdateTitle(hwnd);
            next_title = now + std::chrono::seconds(1);
        }
        UpdateDebugOverlay();
    }

    PrintPresentSummary();
    WritePresentLog();
    StopSimpleProducerControl(app);
    DestroyDebugOverlay();
    app.renderer.Shutdown();
    if (app.sidecar.process)
        TerminateProcess(app.sidecar.process, 0);
    if (avrt_handle)
        AvRevertMmThreadCharacteristics(avrt_handle);
    timeEndPeriod(1);
    return 0;
}
