#include "cuda_dwab_decoder.h"
#include "d3d12_shared_ring.h"
#include "dwab_stream_protocol.h"
#include "sequence_probe.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
enum FrameState : uint8_t { Missing = 0, Preparing = 1, Prepared = 2, Uploading = 3, Resident = 4 };
constexpr int kReservedSlot = -2;
constexpr int kRingSlots = 1536;
constexpr int kDefaultActiveWindowSlots = 384;
constexpr int kDefaultPrepareSlots = 128;
constexpr int kDefaultPrepareAheadFrames = 1024;
constexpr int kDefaultPrepareWorkers = 4;
constexpr int kPlaybackPrepareLead = 96;

struct State
{
    SequenceProbeResult probe;
    D3D12SharedTextureRing ring;
    std::vector<uint8_t> states;
    std::vector<int> frame_to_slot;
    std::vector<int> slot_to_frame;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> prepared;
    std::vector<int> prepared_slot;
    std::vector<std::chrono::high_resolution_clock::time_point> prepared_ready_time;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> slots;
    std::vector<int> free_slots;
    std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable free_cv;
    std::atomic<bool> stop { false };
    std::atomic<int> prepares { 0 };
    std::atomic<int> uploads { 0 };
    std::atomic<int> current { 0 };
    std::atomic<double> last_prepare_ms { 0.0 };
    HANDLE shared_mapping = nullptr;
    dwab_stream::SharedState* shared = nullptr;
    int upload_cursor = 0;
    std::filesystem::path trace_log_path;
    std::ofstream trace_log;
    std::mutex trace_mutex;
    int active_window_slots = kDefaultActiveWindowSlots;
    int prepare_slots = kDefaultPrepareSlots;
    int prepare_workers = kDefaultPrepareWorkers;
    int prepare_ahead_frames = kDefaultPrepareAheadFrames;
    int chunk_threads = 12;
    DWORD parent_pid = 0;
    HANDLE parent_process = nullptr;
    std::wstring stream_name_override;
    D3D12SharedTextureRing::OutputFormat output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
    int bc6_quality = 1;
};

State g;
using Clock = std::chrono::high_resolution_clock;

double MsBetween(Clock::time_point start, Clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

int WrapFrame(int frame)
{
    const int total = static_cast<int>(g.probe.files.size());
    if (total <= 0)
        return 0;
    const int wrapped = frame % total;
    return wrapped < 0 ? wrapped + total : wrapped;
}

int RequestedFrame()
{
    return g.shared ? WrapFrame(g.shared->requested_frame) : 0;
}

int ActiveWindowSize()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    const int usable_slots = std::max<int>(1, static_cast<int>(g.ring.SlotCount()) - 4);
    return std::min<int>(total, std::min<int>(usable_slots, std::max<int>(1, g.active_window_slots)));
}

int PrepareWindowSize()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    return std::min<int>(total, std::max<int>(ActiveWindowSize(), std::max<int>(1, g.prepare_ahead_frames)));
}

int PrefillWindowSize()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    const int usable_slots = std::max<int>(1, static_cast<int>(g.ring.SlotCount()) - 4);
    return std::min<int>(total, usable_slots);
}

int PreparedLeadLocked()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    const int start = RequestedFrame();
    const int window = PrepareWindowSize();
    int lead = 0;
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        const uint8_t state = g.states[static_cast<size_t>(frame)];
        if (state != Prepared && state != Uploading && state != Resident)
            break;
        ++lead;
    }
    return lead;
}

dwab_stream::TextureFormat ProtocolTextureFormat()
{
    return g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u
        ? dwab_stream::TextureFormat::Bc6u
        : dwab_stream::TextureFormat::Rgba16Float;
}

const wchar_t* OutputFormatName()
{
    return g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u ? L"bc6u" : L"rgba16f";
}

int ParseBc6Quality(const std::wstring& value)
{
    std::wstring lower = value;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    if (lower == L"fast" || lower == L"0")
        return 0;
    if (lower == L"normal" || lower == L"high" || lower == L"quality" || lower == L"1")
        return 1;
    return std::clamp(_wtoi(lower.c_str()), 0, 1);
}

const wchar_t* Bc6QualityName()
{
    return g.bc6_quality <= 0 ? L"fast" : L"normal";
}

int ForwardDistance(int from_frame, int to_frame)
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    return (WrapFrame(to_frame) - WrapFrame(from_frame) + total) % total;
}

bool IsFrameInActiveWindow(int frame_index)
{
    const int window = ActiveWindowSize();
    return frame_index >= 0 && window > 0 && ForwardDistance(RequestedFrame(), frame_index) < window;
}

bool IsUploadSlotProtected(size_t slot)
{
    if (!g.shared)
        return false;
    for (uint32_t i = 0; i < dwab_stream::kProtectedSlots; ++i)
    {
        if (g.shared->protected_slots[i] == static_cast<int32_t>(slot))
            return true;
    }
    return false;
}

int AcquireUploadSlotLocked(int frame_index)
{
    if (frame_index >= 0 && frame_index < static_cast<int>(g.frame_to_slot.size()))
    {
        const int existing = g.frame_to_slot[static_cast<size_t>(frame_index)];
        if (existing >= 0 && existing < static_cast<int>(g.slot_to_frame.size()))
            return existing;
    }

    for (size_t slot = 0; slot < g.slot_to_frame.size(); ++slot)
    {
        if (IsUploadSlotProtected(slot))
            continue;
        if (g.slot_to_frame[slot] == -1)
        {
            g.slot_to_frame[slot] = kReservedSlot;
            return static_cast<int>(slot);
        }
    }

    for (size_t slot = 0; slot < g.slot_to_frame.size(); ++slot)
    {
        if (IsUploadSlotProtected(slot))
            continue;
        const int old_frame = g.slot_to_frame[slot];
        if (old_frame < 0 || IsFrameInActiveWindow(old_frame))
            continue;

        if (old_frame < static_cast<int>(g.frame_to_slot.size()))
        {
            g.frame_to_slot[static_cast<size_t>(old_frame)] = -1;
            if (g.states[static_cast<size_t>(old_frame)] == Resident)
                g.states[static_cast<size_t>(old_frame)] = Missing;
        }
        g.slot_to_frame[slot] = kReservedSlot;
        return static_cast<int>(slot);
    }

    return -1;
}

std::wstring MakeStreamName(const std::filesystem::path& folder)
{
    if (!g.stream_name_override.empty())
        return g.stream_name_override;

    std::wstring name = folder.filename().wstring();
    if (name.empty())
        name = L"default";
    for (wchar_t& ch : name)
    {
        if (!std::iswalnum(ch))
            ch = L'_';
    }
    return L"Local\\DwabStreamD3D12_v2_" + name;
}

void CopyWideTruncated(wchar_t* dst, size_t capacity, const std::wstring& src)
{
    if (!dst || capacity == 0)
        return;
    const size_t count = std::min(capacity - 1, src.size());
    wmemcpy(dst, src.c_str(), count);
    dst[count] = L'\0';
}

bool InitShared(const std::wstring& name, const std::filesystem::path& folder, std::wstring& error)
{
    SECURITY_DESCRIPTOR sd {};
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE);
    SECURITY_ATTRIBUTES sa {};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = &sd;
    sa.bInheritHandle = FALSE;

    g.shared_mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        &sa,
        PAGE_READWRITE,
        0,
        static_cast<DWORD>(sizeof(dwab_stream::SharedState)),
        name.c_str());
    if (!g.shared_mapping)
    {
        error = L"CreateFileMappingW failed.";
        return false;
    }
    g.shared = static_cast<dwab_stream::SharedState*>(
        MapViewOfFile(g.shared_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(dwab_stream::SharedState)));
    if (!g.shared)
    {
        error = L"MapViewOfFile failed.";
        CloseHandle(g.shared_mapping);
        g.shared_mapping = nullptr;
        return false;
    }
    *g.shared = dwab_stream::SharedState {};
    g.shared->width = static_cast<uint32_t>(g.probe.first_frame.width);
    g.shared->height = static_cast<uint32_t>(g.probe.first_frame.height);
    g.shared->frame_count = static_cast<uint32_t>(g.probe.files.size());
    g.shared->slot_count = static_cast<uint32_t>(std::min<size_t>(g.ring.SlotCount(), dwab_stream::kMaxSlots));
    g.shared->direct_gpu_textures = 3u;
    g.shared->state = static_cast<uint32_t>(dwab_stream::StreamState::Caching);
    g.shared->texture_format = static_cast<uint32_t>(ProtocolTextureFormat());
    g.shared->compression_flags = g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u
        ? (1u | (static_cast<uint32_t>(g.bc6_quality) << 8))
        : 0u;
    CopyWideTruncated(g.shared->stream_name, dwab_stream::kMaxNameChars, name);
    CopyWideTruncated(g.shared->sequence_path, dwab_stream::kMaxPathChars, folder.wstring());
    for (size_t i = 0; i < g.ring.SlotCount() && i < dwab_stream::kMaxSlots; ++i)
    {
        CopyWideTruncated(g.shared->slots[i].shared_texture_name, dwab_stream::kMaxNameChars, g.ring.GetSlotInfo(i).shared_name);
    }
    return true;
}

void ShutdownShared()
{
    if (g.shared)
    {
        g.shared->state = static_cast<uint32_t>(dwab_stream::StreamState::Stopped);
        UnmapViewOfFile(g.shared);
        g.shared = nullptr;
    }
    if (g.shared_mapping)
    {
        CloseHandle(g.shared_mapping);
        g.shared_mapping = nullptr;
    }
}

void PublishSlot(size_t slot_index)
{
    if (!g.shared || slot_index >= g.ring.SlotCount() || slot_index >= dwab_stream::kMaxSlots)
        return;
    const auto& info = g.ring.GetSlotInfo(slot_index);
    auto& out = g.shared->slots[slot_index];
    out.frame_index = info.frame_index;
    out.ready = info.ready ? 1u : 0u;
    out.upload_serial = info.upload_serial;
    CopyWideTruncated(out.shared_texture_name, dwab_stream::kMaxNameChars, info.shared_name);
}

void PublishAllSlotsStable()
{
    if (!g.shared)
        return;
    ++g.shared->present_serial;
    MemoryBarrier();
    const size_t slot_count = std::min<size_t>(g.ring.SlotCount(), dwab_stream::kMaxSlots);
    for (size_t slot = 0; slot < slot_count; ++slot)
        PublishSlot(slot);
    g.shared->current_frame = g.current.load();
    MemoryBarrier();
    ++g.shared->present_serial;
}

void PublishSlotStable(size_t slot_index)
{
    if (!g.shared)
        return;
    ++g.shared->present_serial;
    MemoryBarrier();
    PublishSlot(slot_index);
    g.shared->current_frame = g.current.load();
    MemoryBarrier();
    ++g.shared->present_serial;
}

void PublishSlotReservedStable(size_t slot_index)
{
    if (!g.shared || slot_index >= dwab_stream::kMaxSlots)
        return;
    ++g.shared->present_serial;
    MemoryBarrier();
    auto& out = g.shared->slots[slot_index];
    out.frame_index = -1;
    out.ready = 0;
    MemoryBarrier();
    ++g.shared->present_serial;
}

void PublishStats(dwab_stream::StreamState state)
{
    if (!g.shared)
        return;
    int resident = 0;
    {
        std::scoped_lock lock(g.mutex);
        for (int frame : g.slot_to_frame)
        {
            if (frame >= 0)
                ++resident;
        }
    }
    g.shared->state = static_cast<uint32_t>(state);
    g.shared->uploads = g.ring.UploadCount();
    g.shared->prepares = static_cast<uint64_t>(g.prepares.load());
    g.shared->current_frame = g.current.load();
    g.shared->resident_count = resident;
    g.shared->active_window = static_cast<int32_t>(ActiveWindowSize());
    g.shared->last_prepare_ms = g.last_prepare_ms.load();
    g.shared->last_upload_ms = g.ring.LastUploadMs();
    MemoryBarrier();
}

int ResidentCountLocked()
{
    int resident = 0;
    for (int frame : g.slot_to_frame)
    {
        if (frame >= 0)
            ++resident;
    }
    return resident;
}

void TraceUploadRow(
    int frame_index,
    int ring_slot,
    const CudaDwabPreparedFrame& frame,
    double queue_wait_ms,
    double reconstruct_ms,
    double cuda_copy_ms,
    double bc6_ms,
    double upload_total_ms,
    double publish_ms,
    double prepare_to_resident_ms,
    int resident_count)
{
    if (!g.trace_log.is_open())
        return;

    std::scoped_lock trace_lock(g.trace_mutex);
    g.trace_log
        << "upload,"
        << frame_index << ','
        << ring_slot << ','
        << frame.prepare_ms << ','
        << frame.read_ms << ','
        << frame.cpu_decode_ms << ','
        << frame.ac_huffman_ms << ','
        << frame.dc_decode_ms << ','
        << frame.ac_meta_ms << ','
        << queue_wait_ms << ','
        << reconstruct_ms << ','
        << cuda_copy_ms << ','
        << bc6_ms << ','
        << upload_total_ms << ','
        << publish_ms << ','
        << prepare_to_resident_ms << ','
        << g.uploads.load() << ','
        << g.prepares.load() << ','
        << resident_count << ','
        << ActiveWindowSize() << ','
        << RequestedFrame()
        << '\n';
}

int FindPrepareJobLocked()
{
    const int total = static_cast<int>(g.states.size());
    const int start = RequestedFrame();
    const int window = PrepareWindowSize();
    const int prefill_window = PrefillWindowSize();
    const bool prefill = g.uploads.load() < prefill_window;
    const int max_playback_lead = prefill
        ? std::min(window, prefill_window)
        : std::min(window, ActiveWindowSize() + kPlaybackPrepareLead);
    if (PreparedLeadLocked() >= max_playback_lead)
        return -1;
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        if (g.states[static_cast<size_t>(frame)] == Missing)
        {
            g.states[static_cast<size_t>(frame)] = Preparing;
            return frame;
        }
    }
    return -1;
}

void PrepareWorker()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (!g.stop.load())
    {
        int slot_id = -1;
        int frame_index = -1;
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        {
            std::unique_lock lock(g.mutex);
            g.free_cv.wait(lock, [] { return g.stop.load() || !g.free_slots.empty(); });
            if (g.stop.load())
                return;
            slot_id = g.free_slots.back();
            g.free_slots.pop_back();
            frame = g.slots[static_cast<size_t>(slot_id)];
            frame_index = FindPrepareJobLocked();
            if (frame_index < 0)
            {
                g.free_slots.push_back(slot_id);
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
        }

        std::wstring error;
        const bool ok = PrepareDwabFrameCudaInput(g.probe.files[static_cast<size_t>(frame_index)], g.chunk_threads, *frame, error);
        {
            std::scoped_lock lock(g.mutex);
            if (ok)
            {
                g.last_prepare_ms = frame->prepare_ms;
                g.prepared[static_cast<size_t>(frame_index)] = frame;
                g.prepared_slot[static_cast<size_t>(frame_index)] = slot_id;
                g.prepared_ready_time[static_cast<size_t>(frame_index)] = Clock::now();
                g.states[static_cast<size_t>(frame_index)] = Prepared;
                ++g.prepares;
            }
            else
            {
                g.free_slots.push_back(slot_id);
                g.states[static_cast<size_t>(frame_index)] = Missing;
                std::wcerr << L"prepare failed " << frame_index << L": " << error << L"\n";
            }
        }
        g.cv.notify_all();
        g.free_cv.notify_one();
    }
}

int FindUploadJobLocked()
{
    const int total = static_cast<int>(g.states.size());
    const int start = RequestedFrame();
    const int prefill_window = PrefillWindowSize();
    const int window = g.uploads.load() < prefill_window ? prefill_window : ActiveWindowSize();
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        if (g.states[static_cast<size_t>(frame)] == Prepared)
        {
            g.states[static_cast<size_t>(frame)] = Uploading;
            return frame;
        }
    }
    return -1;
}

void UploadWorker()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    while (!g.stop.load())
    {
        int frame_index = -1;
        int prep_slot = -1;
        int ring_slot_id = -1;
        Clock::time_point prepared_at {};
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        {
            std::unique_lock lock(g.mutex);
            g.cv.wait_for(lock, std::chrono::milliseconds(10), [] {
                return g.stop.load() || std::any_of(g.states.begin(), g.states.end(), [](uint8_t s) { return s == Prepared; });
            });
            if (g.stop.load())
                return;
            frame_index = FindUploadJobLocked();
            if (frame_index < 0)
                continue;
            ring_slot_id = AcquireUploadSlotLocked(frame_index);
            if (ring_slot_id < 0)
            {
                g.states[static_cast<size_t>(frame_index)] = Prepared;
                continue;
            }
            PublishSlotReservedStable(static_cast<size_t>(ring_slot_id));
            frame = g.prepared[static_cast<size_t>(frame_index)];
            prep_slot = g.prepared_slot[static_cast<size_t>(frame_index)];
            prepared_at = g.prepared_ready_time[static_cast<size_t>(frame_index)];
            g.prepared[static_cast<size_t>(frame_index)].reset();
            g.prepared_slot[static_cast<size_t>(frame_index)] = -1;
        }

        const size_t ring_slot = static_cast<size_t>(ring_slot_id);
        std::wstring error;
        const auto upload_started = Clock::now();
        const double queue_wait_ms = prepared_at.time_since_epoch().count() != 0 ? MsBetween(prepared_at, upload_started) : 0.0;
        const bool ok = frame && g.ring.UploadPreparedCudaToSlot(ring_slot, frame_index, *frame, error);
        const double reconstruct_ms = g.ring.LastReconstructMs();
        const double cuda_copy_ms = g.ring.LastCudaCopyMs();
        const double bc6_ms = g.ring.LastBc6DispatchMs();
        const double upload_total_ms = g.ring.LastUploadMs();
        double publish_ms = 0.0;
        double prepare_to_resident_ms = 0.0;
        int resident_after = 0;
        {
            std::scoped_lock lock(g.mutex);
            if (ok)
            {
                if (ring_slot < g.slot_to_frame.size())
                {
                    const int old_frame = g.slot_to_frame[ring_slot];
                    if (old_frame >= 0 && old_frame < static_cast<int>(g.frame_to_slot.size()))
                    {
                        g.frame_to_slot[static_cast<size_t>(old_frame)] = -1;
                        if (g.states[static_cast<size_t>(old_frame)] == Resident)
                            g.states[static_cast<size_t>(old_frame)] = Missing;
                    }
                    g.slot_to_frame[ring_slot] = frame_index;
                }
                if (frame_index >= 0 && frame_index < static_cast<int>(g.frame_to_slot.size()))
                    g.frame_to_slot[static_cast<size_t>(frame_index)] = static_cast<int>(ring_slot);
                g.states[static_cast<size_t>(frame_index)] = Resident;
                ++g.uploads;
                g.current = frame_index;
                const auto publish_started = Clock::now();
                PublishSlotStable(ring_slot);
                publish_ms = MsBetween(publish_started, Clock::now());
                prepare_to_resident_ms = prepared_at.time_since_epoch().count() != 0 ? MsBetween(prepared_at, Clock::now()) : upload_total_ms;
                resident_after = ResidentCountLocked();
            }
            else
            {
                if (ring_slot < g.slot_to_frame.size())
                    g.slot_to_frame[ring_slot] = -1;
                g.states[static_cast<size_t>(frame_index)] = Missing;
                std::wcerr << L"d3d12 upload failed " << frame_index << L": " << error << L"\n";
            }
            if (prep_slot >= 0)
                g.free_slots.push_back(prep_slot);
        }
        g.free_cv.notify_one();
        if (ok && frame)
        {
            TraceUploadRow(
                frame_index,
                ring_slot_id,
                *frame,
                queue_wait_ms,
                reconstruct_ms,
                cuda_copy_ms,
                bc6_ms,
                upload_total_ms,
                publish_ms,
                prepare_to_resident_ms,
                resident_after);
        }
    }
}
}

int wmain(int argc, wchar_t** argv)
{
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    const std::filesystem::path folder = argc > 1 ? argv[1] : L"E:\\ExrPlayer\\TestFootage\\Front";
    bool serve = false;
    int max_frames = 240;
    for (int i = 2; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--serve")
        {
            serve = true;
            max_frames = INT_MAX;
        }
        else if (arg == L"--parent-pid" && (i + 1) < argc)
        {
            g.parent_pid = static_cast<DWORD>(_wtoi(argv[++i]));
        }
        else if (arg == L"--stream-name" && (i + 1) < argc)
        {
            g.stream_name_override = argv[++i];
        }
        else if (arg == L"--bc6u")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            g.bc6_quality = 1;
        }
        else if (arg == L"--bc6u-fast")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            g.bc6_quality = 0;
        }
        else if (arg == L"--bc6u-normal" || arg == L"--bc6u-high")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            g.bc6_quality = 1;
        }
        else if ((arg == L"--bc6u-quality" || arg == L"--bc6-quality") && (i + 1) < argc)
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            g.bc6_quality = ParseBc6Quality(argv[++i]);
        }
        else if (arg == L"--rgba16f")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Rgba16Float;
        }
        else if ((arg == L"--format" || arg == L"--texture-format") && (i + 1) < argc)
        {
            std::wstring value = argv[++i];
            std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            if (value == L"bc6u" || value == L"bc6h" || value == L"bc6h_uf16")
                g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            else if (value == L"rgba16f" || value == L"float16" || value == L"half")
                g.output_format = D3D12SharedTextureRing::OutputFormat::Rgba16Float;
            else
                std::wcerr << L"warning: unknown texture format '" << value << L"', keeping " << OutputFormatName() << L"\n";
        }
        else if (arg == L"--prepare-workers" && (i + 1) < argc)
        {
            g.prepare_workers = std::clamp(_wtoi(argv[++i]), 1, 96);
        }
        else if (arg == L"--prepare-slots" && (i + 1) < argc)
        {
            g.prepare_slots = std::clamp(_wtoi(argv[++i]), 8, 512);
        }
        else if (arg == L"--prepare-ahead" && (i + 1) < argc)
        {
            g.prepare_ahead_frames = std::clamp(_wtoi(argv[++i]), 1, 4096);
        }
        else if (arg == L"--active-window" && (i + 1) < argc)
        {
            g.active_window_slots = std::clamp(_wtoi(argv[++i]), 1, kRingSlots - 4);
        }
        else if (arg == L"--chunk-threads" && (i + 1) < argc)
        {
            g.chunk_threads = std::clamp(_wtoi(argv[++i]), 1, 128);
        }
        else if (arg == L"--trace-log" && (i + 1) < argc)
        {
            g.trace_log_path = argv[++i];
        }
        else if (!serve)
        {
            max_frames = std::max(1, _wtoi(argv[i]));
        }
    }

    const unsigned int hw_threads = std::max(1u, std::thread::hardware_concurrency());
    if (g.prepare_workers == kDefaultPrepareWorkers)
        g.prepare_workers = std::clamp<int>(static_cast<int>(hw_threads + hw_threads / 2), 24, kDefaultPrepareWorkers);
    g.prepare_slots = std::max(g.prepare_slots, g.prepare_workers * 4);

    std::wcerr << L"dwab d3d12 streamer starting folder=" << folder.wstring()
               << L" serve=" << (serve ? L"true" : L"false")
               << L" format=" << OutputFormatName()
               << L" bc6mode=" << Bc6QualityName()
               << L" prepareWorkers=" << g.prepare_workers
               << L" chunkThreads=" << g.chunk_threads
               << L" prepareSlots=" << g.prepare_slots
               << L" prepareAhead=" << g.prepare_ahead_frames
               << L" activeWindow=" << g.active_window_slots
               << L" parentPid=" << g.parent_pid << L"\n";

    if (g.parent_pid != 0)
    {
        g.parent_process = OpenProcess(SYNCHRONIZE, FALSE, g.parent_pid);
        if (!g.parent_process)
        {
            std::wcerr << L"warning: unable to open parent process " << g.parent_pid << L"; sidecar will rely on receiver shutdown\n";
        }
    }

    std::wstring error;
    std::wcerr << L"probing sequence...\n";
    if (!ProbeSequenceFolder(folder, g.probe, error))
    {
        std::wcerr << L"probe failed: " << error << L"\n";
        return 2;
    }
    std::wcerr << L"probe ok frames=" << g.probe.files.size()
               << L" size=" << g.probe.first_frame.width << L"x" << g.probe.first_frame.height << L"\n";

    const std::wstring stream_name = MakeStreamName(folder);
    const size_t ring_slots = std::min<size_t>(kRingSlots, std::max<size_t>(1, g.probe.files.size()));
    std::wcerr << L"initializing d3d12 ring metadata slots=" << ring_slots
               << L" format=" << OutputFormatName()
               << L" bc6mode=" << Bc6QualityName() << L"...\n";
    if (!g.ring.Initialize(g.probe.first_frame.width, g.probe.first_frame.height, ring_slots, stream_name, g.output_format, g.bc6_quality, error))
    {
        std::wcerr << L"d3d12 ring failed: " << error << L"\n";
        return 3;
    }
    std::wcerr << L"d3d12 ring metadata ok\n";
    std::wcerr << L"publishing shared stream " << stream_name << L"...\n";
    if (!InitShared(stream_name, folder, error))
    {
        std::wcerr << L"shared state failed: " << error << L"\n";
        return 4;
    }
    std::wcerr << L"shared stream published\n";

    g.states.assign(g.probe.files.size(), Missing);
    g.frame_to_slot.assign(g.probe.files.size(), -1);
    g.slot_to_frame.assign(g.ring.SlotCount(), -1);
    g.prepared.resize(g.probe.files.size());
    g.prepared_slot.assign(g.probe.files.size(), -1);
    g.prepared_ready_time.resize(g.probe.files.size());
    for (int i = 0; i < g.prepare_slots; ++i)
    {
        g.slots.push_back(std::make_shared<CudaDwabPreparedFrame>());
        g.free_slots.push_back(i);
    }

    std::wcout << L"dwab d3d12 stream shared memory: " << stream_name << L"\n";
    std::wcout << L"shared textures: " << ring_slots << L" size=" << g.probe.first_frame.width << L"x" << g.probe.first_frame.height << L"\n";

    if (!g.trace_log_path.empty())
    {
        g.trace_log.open(g.trace_log_path, std::ios::binary);
        if (g.trace_log)
        {
            g.trace_log << "event,frame,slot,prepareTotalMs,fileReadMs,cpuDwabDecodeMs,acHuffmanMs,dcDecodeMs,acMetaScanMs,queueWaitMs,cudaReconstructMs,cudaToD3DCopyMs,bc6CompressUploadMs,uploadTotalMs,publishMs,prepareToResidentMs,uploads,prepares,resident,activeWindow,requestedFrame\n";
        }
        else
        {
            std::wcerr << L"warning: could not open trace log " << g.trace_log_path.wstring() << L"\n";
        }
    }

    std::vector<std::thread> workers;
    for (int i = 0; i < g.prepare_workers; ++i)
        workers.emplace_back(PrepareWorker);
    std::thread uploader(UploadWorker);

    const auto started = std::chrono::steady_clock::now();
    int last_report = -1;
    uint64_t last_request_serial = g.shared ? g.shared->request_serial : 0;
    while (!g.stop.load())
    {
        if (g.parent_process && WaitForSingleObject(g.parent_process, 0) == WAIT_OBJECT_0)
        {
            std::wcerr << L"parent process exited; shutting down sidecar\n";
            break;
        }

        const uint64_t request_serial = g.shared ? g.shared->request_serial : last_request_serial;
        if (request_serial != last_request_serial)
        {
            last_request_serial = request_serial;
            PublishAllSlotsStable();
            g.cv.notify_one();
        }

        const int uploaded = g.uploads.load();
        PublishStats(dwab_stream::StreamState::Caching);
        if (uploaded != last_report && (uploaded % 30) == 0)
        {
            last_report = uploaded;
            std::wcout << L"uploaded=" << uploaded
                       << L" prepares=" << g.prepares.load()
                       << L" prepMs=" << g.last_prepare_ms.load()
                       << L" uploadMs=" << g.ring.LastUploadMs()
                       << L" reconstructMs=" << g.ring.LastReconstructMs()
                       << L" cudaCopyMs=" << g.ring.LastCudaCopyMs()
                       << L" bc6GpuWaitMs=" << g.ring.LastBc6DispatchMs()
                       << L"\n";
        }
        if (!serve && uploaded >= std::min<int>(max_frames, static_cast<int>(g.probe.files.size())))
            break;
        std::this_thread::sleep_for(serve ? std::chrono::milliseconds(16) : std::chrono::milliseconds(10));
        if (!serve && std::chrono::steady_clock::now() - started > std::chrono::minutes(5))
            break;
    }

    g.stop = true;
    g.cv.notify_all();
    g.free_cv.notify_all();
    for (auto& worker : workers)
        worker.join();
    uploader.join();
    PublishStats(dwab_stream::StreamState::Stopped);
    if (g.trace_log.is_open())
        g.trace_log.close();
    ShutdownShared();
    g.ring.Shutdown();
    if (g.parent_process)
    {
        CloseHandle(g.parent_process);
        g.parent_process = nullptr;
    }
    timeEndPeriod(1);
    return 0;
}
