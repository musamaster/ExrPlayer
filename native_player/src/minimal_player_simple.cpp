#include "d3d11_renderer.h"
#include "cuda_dwab_decoder.h"
#include "playback_core.h"

#include <windows.h>
#include <mmsystem.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
constexpr UINT_PTR TIMER_TITLE = 1;
constexpr int kSeamPrimeCount = 8;
constexpr int kDecodePauseRunway = 30;
constexpr int kDecodeResumeRunway = 12;
constexpr int kCudaUploadThrottleHighGap = 4;
constexpr int kCudaUploadThrottleLowGap = 5;
constexpr DWORD kConservePreparedSlotsMemoryLoad = 76;
constexpr DWORD kTrimPreparedSlotMemoryLoad = 84;
constexpr DWORD kTightTextureMemoryLoad = 86;
constexpr DWORD kConserveTextureMemoryLoad = 78;
constexpr bool kUseCudaD3DInteropUpload = true;

enum PipelineFrameState : uint8_t
{
    PipelineMissing = 0,
    PipelinePreparing = 1,
    PipelinePrepared = 2,
    PipelineUploading = 3
};

struct AppState
{
    HWND hwnd = nullptr;
    std::unique_ptr<D3D11Renderer> renderer;
    PlaybackCore core;
    SequenceProbeResult probe;
    std::thread decode_thread;
    std::thread upload_thread;
    std::thread playback_thread;
    std::atomic<bool> stop { false };
    std::atomic<bool> playing { false };
    std::atomic<bool> auto_play_started { false };
    std::atomic<bool> auto_play_enabled { true };
    std::atomic<int> fps { 60 };
    std::atomic<int> current_frame { 0 };
    std::atomic<int> displayed_frame { 0 };
    std::atomic<int> resident_count { 0 };
    std::atomic<int> upload_cursor { -1 };
    std::atomic<int> upload_burst_remaining { 0 };
    size_t frame_map_count = 0;
    std::unique_ptr<std::atomic<int>[]> frame_to_slot_fast;
    std::unique_ptr<std::atomic<int>[]> slot_to_frame_fast;
    LARGE_INTEGER qpc_frequency {};
    LARGE_INTEGER fps_sample_start {};
    std::atomic<int> presented_frames { 0 };
    std::atomic<double> measured_fps { 0.0 };
    std::atomic<int> playback_drops { 0 };
    std::atomic<bool> upload_throttled { false };
    std::atomic<int> present_epoch { 0 };
    std::mutex present_mutex;
    std::condition_variable present_cv;
    size_t slot_count = 0;
    std::mutex slot_mutex;
    std::vector<int> slot_to_frame;
    std::atomic<bool> decode_paused_for_playback { false };
    bool cuda_pipeline = true;
    std::vector<std::thread> prepare_threads;
    std::thread gpu_upload_thread;
    std::mutex pipeline_mutex;
    std::condition_variable pipeline_cv;
    std::condition_variable pipeline_free_cv;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> pipeline_slots;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> pipeline_prepared;
    std::vector<int> pipeline_prepared_slot;
    std::vector<uint8_t> pipeline_ready;
    std::vector<uint8_t> pipeline_failed;
    std::vector<int> pipeline_free_slots;
    std::atomic<int> pipeline_next_prepare { 0 };
    std::atomic<int> pipeline_prepared_count { 0 };
    std::atomic<int> pipeline_uploaded_count { 0 };
    std::atomic<int> pipeline_failures { 0 };
    std::atomic<double> pipeline_last_prepare_ms { 0.0 };
    std::atomic<double> pipeline_total_prepare_ms { 0.0 };
    std::atomic<double> pipeline_last_gpu_ms { 0.0 };
    std::atomic<double> pipeline_total_gpu_ms { 0.0 };
};

std::unique_ptr<AppState> g_app;

DWORD SystemMemoryLoadPercent()
{
    MEMORYSTATUSEX status {};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status))
        return 0;
    return status.dwMemoryLoad;
}

int ChoosePreparedSlotCount(int cpu_workers)
{
    const DWORD load = SystemMemoryLoadPercent();
    if (load >= kTrimPreparedSlotMemoryLoad)
        return std::max(8, cpu_workers / 2);
    if (load >= kConservePreparedSlotsMemoryLoad)
        return std::max(12, cpu_workers);
    return std::max(20, cpu_workers + 4);
}

size_t ChooseTextureCapacityHint()
{
    const DWORD load = SystemMemoryLoadPercent();
    if (load >= kTightTextureMemoryLoad)
        return 72;
    if (load >= kConserveTextureMemoryLoad)
        return 112;
    return 168;
}

void ReturnPipelineSlotLocked(int slot_id)
{
    if (!g_app || slot_id < 0)
        return;

    if (SystemMemoryLoadPercent() >= kTrimPreparedSlotMemoryLoad &&
        static_cast<size_t>(slot_id) < g_app->pipeline_slots.size())
    {
        g_app->pipeline_slots[static_cast<size_t>(slot_id)] = std::make_shared<CudaDwabPreparedFrame>();
    }
    g_app->pipeline_free_slots.push_back(slot_id);
}

int WrapFrame(int frame_index)
{
    if (!g_app || g_app->probe.files.empty())
        return 0;
    const int total = static_cast<int>(g_app->probe.files.size());
    const int wrapped = frame_index % total;
    return wrapped < 0 ? wrapped + total : wrapped;
}

int ForwardDistance(int from_frame, int to_frame)
{
    if (!g_app || g_app->probe.files.empty())
        return 0;
    const int total = static_cast<int>(g_app->probe.files.size());
    return (WrapFrame(to_frame) - WrapFrame(from_frame) + total) % total;
}

int ActiveWindowSize()
{
    if (!g_app || g_app->slot_count == 0 || g_app->probe.files.empty())
        return 0;
    const int total = static_cast<int>(g_app->probe.files.size());
    const int capacity = static_cast<int>(g_app->slot_count);
    return std::min(total, std::max(1, capacity - 4));
}

int AutoPlayThreshold()
{
    if (!g_app || g_app->probe.files.empty())
        return 0;

    const int total = static_cast<int>(g_app->probe.files.size());
    const int window = ActiveWindowSize();
    if (window <= 0)
        return 0;

    if (window >= total)
        return total;

    // If the full sequence cannot fit in VRAM, start only after the whole
    // rolling playback window is resident so decode has maximum runway.
    return std::min(total, window);
}

bool IsInActiveWindow(int frame_index)
{
    const int window = ActiveWindowSize();
    if (window <= 0)
        return false;
    return ForwardDistance(g_app->current_frame.load(), frame_index) < window;
}

int FindSlotForFrameLocked(int frame_index)
{
    if (!g_app || frame_index < 0)
        return -1;
    for (size_t i = 0; i < g_app->slot_to_frame.size(); ++i)
    {
        if (g_app->slot_to_frame[i] == frame_index)
            return static_cast<int>(i);
    }
    return -1;
}

int FastSlotForFrame(int frame_index)
{
    if (!g_app ||
        !g_app->frame_to_slot_fast ||
        !g_app->slot_to_frame_fast ||
        frame_index < 0 ||
        static_cast<size_t>(frame_index) >= g_app->frame_map_count)
    {
        return -1;
    }

    const int slot = g_app->frame_to_slot_fast[static_cast<size_t>(frame_index)].load(std::memory_order_acquire);
    if (slot < 0 || static_cast<size_t>(slot) >= g_app->slot_count)
        return -1;

    const int mapped_frame = g_app->slot_to_frame_fast[static_cast<size_t>(slot)].load(std::memory_order_acquire);
    return mapped_frame == frame_index ? slot : -1;
}

void PublishSlotMapping(int slot, int frame_index)
{
    if (!g_app ||
        !g_app->frame_to_slot_fast ||
        !g_app->slot_to_frame_fast ||
        slot < 0 ||
        static_cast<size_t>(slot) >= g_app->slot_count ||
        frame_index < 0 ||
        static_cast<size_t>(frame_index) >= g_app->frame_map_count)
    {
        return;
    }

    const int old_frame = g_app->slot_to_frame_fast[static_cast<size_t>(slot)].exchange(frame_index, std::memory_order_acq_rel);
    if (old_frame >= 0 && old_frame != frame_index && static_cast<size_t>(old_frame) < g_app->frame_map_count)
    {
        int expected = slot;
        g_app->frame_to_slot_fast[static_cast<size_t>(old_frame)].compare_exchange_strong(
            expected,
            -1,
            std::memory_order_acq_rel);
    }
    g_app->frame_to_slot_fast[static_cast<size_t>(frame_index)].store(slot, std::memory_order_release);
}

void PublishResidentSlot(int slot, int frame_index, bool used_free_slot)
{
    if (!g_app || slot < 0 || static_cast<size_t>(slot) >= g_app->slot_count)
        return;

    std::scoped_lock lock(g_app->slot_mutex);
    if (used_free_slot)
        ++g_app->resident_count;
    const int old_frame = g_app->slot_to_frame[static_cast<size_t>(slot)];
    if (old_frame >= 0 && old_frame != frame_index && static_cast<size_t>(old_frame) < g_app->frame_map_count)
    {
        int expected = slot;
        g_app->frame_to_slot_fast[static_cast<size_t>(old_frame)].compare_exchange_strong(
            expected,
            -1,
            std::memory_order_acq_rel);
    }
    g_app->slot_to_frame[static_cast<size_t>(slot)] = frame_index;
    PublishSlotMapping(slot, frame_index);
}

bool RetireSlotBeforeUpload(int slot)
{
    if (!g_app || slot < 0 || static_cast<size_t>(slot) >= g_app->slot_count)
        return false;

    std::scoped_lock lock(g_app->slot_mutex);
    const int old_frame = g_app->slot_to_frame[static_cast<size_t>(slot)];
    if (old_frame < 0)
        return true;

    if (static_cast<size_t>(old_frame) < g_app->frame_map_count)
    {
        int expected = slot;
        g_app->frame_to_slot_fast[static_cast<size_t>(old_frame)].compare_exchange_strong(
            expected,
            -1,
            std::memory_order_acq_rel);
    }
    g_app->slot_to_frame_fast[static_cast<size_t>(slot)].store(-1, std::memory_order_release);
    g_app->slot_to_frame[static_cast<size_t>(slot)] = -1;
    if (g_app->resident_count.load() > 0)
        --g_app->resident_count;
    return true;
}

int AcquireSlotForFrameLocked(int frame_index)
{
    const int existing = FindSlotForFrameLocked(frame_index);
    if (existing >= 0)
        return existing;

    for (size_t i = 0; i < g_app->slot_to_frame.size(); ++i)
    {
        if (g_app->slot_to_frame[i] < 0)
            return static_cast<int>(i);
    }

    int best_slot = -1;
    int best_distance = -1;
    for (size_t i = 0; i < g_app->slot_to_frame.size(); ++i)
    {
        const int resident_frame = g_app->slot_to_frame[i];
        if (resident_frame < 0)
            return static_cast<int>(i);
        if (IsInActiveWindow(resident_frame))
            continue;

        const int distance = ForwardDistance(g_app->current_frame.load(), resident_frame);
        if (distance > best_distance)
        {
            best_distance = distance;
            best_slot = static_cast<int>(i);
        }
    }
    return best_slot;
}

bool IsResident(int frame_index)
{
    if (!g_app || frame_index < 0)
        return false;
    const int slot = FastSlotForFrame(frame_index);
    return slot >= 0 && g_app->renderer->IsSlotReady(static_cast<size_t>(slot));
}

bool UploadFrameToRing(int frame_index)
{
    if (!g_app || !g_app->renderer || frame_index < 0 || static_cast<size_t>(frame_index) >= g_app->probe.files.size())
        return false;

    const int fast_slot = FastSlotForFrame(frame_index);
    if (fast_slot >= 0 && g_app->renderer->IsSlotReady(static_cast<size_t>(fast_slot)))
        return true;

    int slot = -1;
    bool used_free_slot = false;
    {
        std::scoped_lock lock(g_app->slot_mutex);
        slot = FindSlotForFrameLocked(frame_index);
        if (slot >= 0 &&
            g_app->renderer->IsSlotReady(static_cast<size_t>(slot)))
            return true;
        if (slot < 0)
        {
            slot = AcquireSlotForFrameLocked(frame_index);
            if (slot < 0)
                return false;
            used_free_slot = g_app->slot_to_frame[static_cast<size_t>(slot)] < 0;
        }
    }

    std::wstring error;
    bool ok = g_app->core.WithDecodedFrame(frame_index, [&](const DecodedFrame& frame) {
        if (g_app->playing.load())
        {
            return g_app->renderer->TryUploadToSlot(
                static_cast<size_t>(slot),
                static_cast<size_t>(frame_index),
                frame,
                error);
        }
        return g_app->renderer->UploadToSlot(
            static_cast<size_t>(slot),
            static_cast<size_t>(frame_index),
            frame,
            error);
    });
    if (!ok)
        return false;

    PublishResidentSlot(slot, frame_index, used_free_slot);
    return true;
}

void WaitForUploadPacingSlot();

bool UploadPreparedFrameToRing(int frame_index, const CudaDwabPreparedFrame& prepared, std::wstring* out_error = nullptr)
{
    if (!g_app || !g_app->renderer || frame_index < 0 || static_cast<size_t>(frame_index) >= g_app->probe.files.size())
        return false;

    const int fast_slot = FastSlotForFrame(frame_index);
    if (fast_slot >= 0 && g_app->renderer->IsSlotReady(static_cast<size_t>(fast_slot)))
        return true;

    int slot = -1;
    bool used_free_slot = false;
    {
        std::scoped_lock lock(g_app->slot_mutex);
        slot = FindSlotForFrameLocked(frame_index);
        if (slot < 0)
        {
            slot = AcquireSlotForFrameLocked(frame_index);
            if (slot < 0)
                return false;
            used_free_slot = g_app->slot_to_frame[static_cast<size_t>(slot)] < 0;
        }
    }

    std::wstring error;
    bool uploaded = false;
    if constexpr (kUseCudaD3DInteropUpload)
    {
        uploaded = g_app->renderer->UploadPreparedCudaToSlot(
            static_cast<size_t>(slot),
            static_cast<size_t>(frame_index),
            prepared,
            error,
            [slot] { RetireSlotBeforeUpload(slot); });
        if (!uploaded)
        {
            DecodedFrame decoded;
            std::wstring fallback_error;
            uploaded =
                ReconstructPreparedDwabFrameCuda(prepared, false, decoded, fallback_error) &&
                g_app->renderer->UploadToSlot(
                    static_cast<size_t>(slot),
                    static_cast<size_t>(frame_index),
                    decoded,
                    fallback_error);
            if (uploaded)
                error.clear();
            else if (!fallback_error.empty())
                error += L" | fallback: " + fallback_error;
        }
    }
    else
    {
        DecodedFrame decoded;
        uploaded =
            ReconstructPreparedDwabFrameCuda(prepared, false, decoded, error) &&
            g_app->renderer->UploadToSlot(
                static_cast<size_t>(slot),
                static_cast<size_t>(frame_index),
                decoded,
                error);
    }

    if (!uploaded)
    {
        if (out_error)
            *out_error = error;
        OutputDebugStringW((L"UploadPreparedCudaToSlot failed: " + error + L"\n").c_str());
        return false;
    }

    PublishResidentSlot(slot, frame_index, used_free_slot);
    return true;
}

bool RenderFrameIfResident(int frame_index)
{
    if (!g_app || !g_app->renderer || frame_index < 0 || static_cast<size_t>(frame_index) >= g_app->probe.files.size())
        return false;

    const int slot = FastSlotForFrame(frame_index);
    if (slot < 0 || !g_app->renderer->IsSlotReady(static_cast<size_t>(slot)))
        return false;

    g_app->renderer->RenderSlot(static_cast<size_t>(slot));
    g_app->displayed_frame = frame_index;
    ++g_app->presented_frames;

    g_app->present_epoch.fetch_add(1, std::memory_order_acq_rel);
    g_app->present_cv.notify_all();

    LARGE_INTEGER now {};
    QueryPerformanceCounter(&now);
    const double elapsed_ms =
        (static_cast<double>(now.QuadPart - g_app->fps_sample_start.QuadPart) * 1000.0) /
        static_cast<double>(std::max<LONGLONG>(1, g_app->qpc_frequency.QuadPart));
    if (elapsed_ms >= 250.0)
    {
        g_app->measured_fps = (static_cast<double>(g_app->presented_frames.exchange(0)) * 1000.0) / elapsed_ms;
        g_app->fps_sample_start = now;
    }
    return true;
}

D3D11Renderer::DisplayTransform NextDisplayTransform(D3D11Renderer::DisplayTransform transform)
{
    using Transform = D3D11Renderer::DisplayTransform;
    switch (transform)
    {
    case Transform::Linear:
        return Transform::Aces13Srgb;
    case Transform::Aces13Srgb:
        return Transform::Aces20Srgb;
    case Transform::Aces20Srgb:
    default:
        return Transform::Linear;
    }
}

int CountForwardResident(int start_frame, int max_count)
{
    if (!g_app || g_app->probe.files.empty() || max_count <= 0)
        return 0;

    const int total = static_cast<int>(g_app->probe.files.size());
    const int start = WrapFrame(start_frame);
    int count = 0;
    for (int offset = 0; offset < max_count; ++offset)
    {
        const int frame = (start + offset) % total;
        if (!IsResident(frame))
            break;
        ++count;
    }
    return count;
}

void PrimeFrames(int start_frame, int count)
{
    if (!g_app || g_app->probe.files.empty() || count <= 0)
        return;
    if (g_app->cuda_pipeline)
        return;

    const int total = static_cast<int>(g_app->probe.files.size());
    int frame = ((start_frame % total) + total) % total;
    for (int i = 0; i < count; ++i)
    {
        UploadFrameToRing(frame);
        frame = (frame + 1) % total;
    }
}

void RequestUploadFrom(int frame_index, int burst_count = 1)
{
    if (!g_app || g_app->probe.files.empty())
        return;
    g_app->upload_cursor = WrapFrame(frame_index);
    g_app->upload_burst_remaining = std::max(1, burst_count);
}

bool UploadNextMissingInWindow()
{
    if (!g_app || g_app->probe.files.empty())
        return false;

    const int total = static_cast<int>(g_app->probe.files.size());
    const int window = ActiveWindowSize();
    const int start = WrapFrame(g_app->current_frame.load());
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = (start + offset) % total;
        if (IsResident(frame))
            continue;
        if (!g_app->core.IsReady(frame))
            return false;
        return UploadFrameToRing(frame);
    }
    return false;
}

std::wstring FormatFixed(double value, int decimals)
{
    std::wostringstream stream;
    stream << std::fixed << std::setprecision(decimals) << value;
    return stream.str();
}

std::wstring BuildTitle()
{
    if (!g_app) return L"Minimal EXR Player Simple";
    const std::wstring display =
        g_app->renderer
            ? D3D11Renderer::DisplayTransformName(g_app->renderer->GetDisplayTransform())
            : L"Unknown";
    if (g_app->cuda_pipeline)
    {
        const int prepared = g_app->pipeline_prepared_count.load();
        const int uploaded = g_app->pipeline_uploaded_count.load();
        int queued = 0;
        {
            std::scoped_lock lock(g_app->pipeline_mutex);
            for (const uint8_t state : g_app->pipeline_ready)
            {
                if (state == PipelinePreparing || state == PipelinePrepared || state == PipelineUploading)
                    ++queued;
            }
        }
        const double avg_prepare = prepared > 0
            ? g_app->pipeline_total_prepare_ms.load() / static_cast<double>(prepared)
            : 0.0;
        const double avg_gpu = uploaded > 0
            ? g_app->pipeline_total_gpu_ms.load() / static_cast<double>(uploaded)
            : 0.0;
        return L"Simple Player CUDA pipeline  frame " + std::to_wstring(g_app->displayed_frame.load()) +
            L"  queued " + std::to_wstring(queued) +
            L"  resident " + std::to_wstring(g_app->resident_count.load()) + L"/" + std::to_wstring(g_app->slot_count) +
            L"  runway " + std::to_wstring(CountForwardResident(g_app->current_frame.load(), AutoPlayThreshold())) +
            L"/" + std::to_wstring(AutoPlayThreshold()) +
            L"  failures " + std::to_wstring(g_app->pipeline_failures.load()) +
            L"  drops " + std::to_wstring(g_app->playback_drops.load()) +
            L"  view " + display +
            L"  fps " + std::to_wstring(static_cast<int>(g_app->measured_fps.load() + 0.5)) +
            L"/" + std::to_wstring(g_app->fps.load()) +
            L"  prep " + FormatFixed(g_app->pipeline_last_prepare_ms.load(), 1) +
            L"ms avg " + FormatFixed(avg_prepare, 1) +
            L"ms  gpu " + FormatFixed(g_app->pipeline_last_gpu_ms.load(), 1) +
            L"ms avg " + FormatFixed(avg_gpu, 1) +
            L"ms";
    }
    const std::wstring decoder = g_app->core.LastDecoderName().empty()
        ? L"waiting"
        : g_app->core.LastDecoderName();
    return L"Simple Player  frame " + std::to_wstring(g_app->displayed_frame.load()) +
        L"  decoded " + std::to_wstring(g_app->core.DecodedCount()) + L"/" + std::to_wstring(g_app->probe.files.size()) +
        L"  resident " + std::to_wstring(g_app->resident_count.load()) + L"/" + std::to_wstring(g_app->slot_count) +
        L"  view " + display +
        L"  fps " + std::to_wstring(static_cast<int>(g_app->measured_fps.load() + 0.5)) +
        L"/" + std::to_wstring(g_app->fps.load()) +
        L"  decode " + FormatFixed(g_app->core.LastDecodeMs(), 1) +
        L"ms avg " + FormatFixed(g_app->core.AverageDecodeMs(), 1) +
        L"ms (" + FormatFixed(g_app->core.DecodeFpsEquivalent(), 1) + L"fps)" +
        L"  " + decoder;
}

bool PipelineMayUploadFrame(int frame_index)
{
    if (!g_app)
        return false;
    if (IsResident(frame_index))
        return true;
    const int window = ActiveWindowSize();
    if (window <= 0)
        return true;
    const int current = WrapFrame(g_app->current_frame.load());
    if (g_app->playing.load())
        return ForwardDistance(current, frame_index) < window;
    if (frame_index <= current)
        return true;
    return ForwardDistance(current, frame_index) < window;
}

bool IsInPipelineWindow(int frame_index)
{
    if (!g_app || frame_index < 0 || g_app->probe.files.empty())
        return false;
    const int window = std::max(1, ActiveWindowSize());
    const int current = WrapFrame(g_app->current_frame.load());
    return ForwardDistance(current, frame_index) < window;
}

bool ShouldThrottleCudaUpload()
{
    if (!g_app || !g_app->playing.load())
        return false;

    const int window = ActiveWindowSize();
    if (window <= 0)
        return false;

    const int runway = CountForwardResident(g_app->current_frame.load(), window);
    const int high_water = std::max(1, window - kCudaUploadThrottleHighGap);
    const int low_water = std::max(1, window - kCudaUploadThrottleLowGap);

    if (g_app->upload_throttled.load())
    {
        if (runway <= low_water)
            g_app->upload_throttled = false;
    }
    else if (runway >= high_water)
    {
        g_app->upload_throttled = true;
    }

    return g_app->upload_throttled.load();
}

void WaitForUploadPacingSlot()
{
    if (!g_app || !g_app->playing.load())
        return;

    const int window = ActiveWindowSize();
    if (window > 0)
    {
        const int runway = CountForwardResident(g_app->current_frame.load(), window);
        if (runway < std::max(1, window - kCudaUploadThrottleLowGap))
            return;
    }

    const int seen_epoch = g_app->present_epoch.load(std::memory_order_acquire);
    std::unique_lock lock(g_app->present_mutex);
    g_app->present_cv.wait_for(lock, std::chrono::milliseconds(20), [&] {
        return g_app->stop.load() ||
            !g_app->playing.load() ||
            g_app->present_epoch.load(std::memory_order_acquire) != seen_epoch;
    });
}

int FindPipelinePrepareJobLocked()
{
    if (!g_app || g_app->probe.files.empty())
        return -1;

    const int total = static_cast<int>(g_app->probe.files.size());
    const int window = std::max(1, ActiveWindowSize());
    const int current = WrapFrame(g_app->current_frame.load());
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = (current + offset) % total;
        if (IsResident(frame))
            continue;
        uint8_t& state = g_app->pipeline_ready[static_cast<size_t>(frame)];
        if (state == PipelineMissing)
        {
            state = PipelinePreparing;
            return frame;
        }
    }
    return -1;
}

int FindPipelineUploadJobLocked()
{
    if (!g_app || g_app->probe.files.empty())
        return -1;

    const int total = static_cast<int>(g_app->probe.files.size());
    const int window = std::max(1, ActiveWindowSize());
    const int current = WrapFrame(g_app->current_frame.load());
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = (current + offset) % total;
        if (g_app->pipeline_ready[static_cast<size_t>(frame)] == PipelinePrepared)
            return frame;
    }
    return -1;
}

void ReleaseOneStalePreparedFrameLocked()
{
    if (!g_app || g_app->probe.files.empty())
        return;

    const int total = static_cast<int>(g_app->probe.files.size());
    for (int frame = 0; frame < total; ++frame)
    {
        if (g_app->pipeline_ready[static_cast<size_t>(frame)] != PipelinePrepared)
            continue;
        if (IsInPipelineWindow(frame))
            continue;

        const int slot_id = g_app->pipeline_prepared_slot[static_cast<size_t>(frame)];
        g_app->pipeline_prepared[static_cast<size_t>(frame)].reset();
        g_app->pipeline_prepared_slot[static_cast<size_t>(frame)] = -1;
        g_app->pipeline_ready[static_cast<size_t>(frame)] = PipelineMissing;
        if (slot_id >= 0)
            ReturnPipelineSlotLocked(slot_id);
        return;
    }
}

void StartCudaPipeline()
{
    const int total = static_cast<int>(g_app->probe.files.size());
    const unsigned int hw = std::thread::hardware_concurrency();
    const int cpu_workers = std::max(4, std::min(16, hw > 0 ? static_cast<int>(hw) - 2 : 12));
    const int prepared_slots = ChoosePreparedSlotCount(cpu_workers);

    g_app->pipeline_slots.reserve(static_cast<size_t>(prepared_slots));
    g_app->pipeline_free_slots.reserve(static_cast<size_t>(prepared_slots));
    for (int i = 0; i < prepared_slots; ++i)
    {
        g_app->pipeline_slots.push_back(std::make_shared<CudaDwabPreparedFrame>());
        g_app->pipeline_free_slots.push_back(i);
    }
    g_app->pipeline_prepared.assign(static_cast<size_t>(total), {});
    g_app->pipeline_prepared_slot.assign(static_cast<size_t>(total), -1);
    g_app->pipeline_ready.assign(static_cast<size_t>(total), 0);
    g_app->pipeline_failed.assign(static_cast<size_t>(total), 0);

    for (int worker = 0; worker < cpu_workers; ++worker)
    {
        g_app->prepare_threads.emplace_back([] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            for (;;)
            {
                int slot_id = -1;
                int index = -1;
                std::shared_ptr<CudaDwabPreparedFrame> frame;
                {
                    std::unique_lock lock(g_app->pipeline_mutex);
                    g_app->pipeline_free_cv.wait(lock, [] {
                        return g_app->stop.load() || !g_app->pipeline_free_slots.empty();
                    });
                    if (g_app->stop.load())
                        return;
                    slot_id = g_app->pipeline_free_slots.back();
                    g_app->pipeline_free_slots.pop_back();
                    frame = g_app->pipeline_slots[static_cast<size_t>(slot_id)];
                    index = FindPipelinePrepareJobLocked();
                    if (index < 0)
                        ReturnPipelineSlotLocked(slot_id);
                }
                if (index < 0)
                {
                    g_app->pipeline_free_cv.notify_one();
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }

                std::wstring error;
                const bool ok = PrepareDwabFrameCudaInput(
                    g_app->probe.files[static_cast<size_t>(index)],
                    1,
                    *frame,
                    error);
                {
                    std::scoped_lock lock(g_app->pipeline_mutex);
                    if (ok)
                    {
                        g_app->pipeline_last_prepare_ms = frame->prepare_ms;
                        g_app->pipeline_total_prepare_ms =
                            g_app->pipeline_total_prepare_ms.load() + frame->prepare_ms;
                        ++g_app->pipeline_prepared_count;
                        g_app->pipeline_prepared[static_cast<size_t>(index)] = frame;
                        g_app->pipeline_prepared_slot[static_cast<size_t>(index)] = slot_id;
                    }
                    else
                    {
                        g_app->pipeline_failed[static_cast<size_t>(index)] = 1;
                        ++g_app->pipeline_failures;
                        ReturnPipelineSlotLocked(slot_id);
                        OutputDebugStringW((L"PrepareDwabFrameCudaInput failed: " + error + L"\n").c_str());
                    }
                    g_app->pipeline_ready[static_cast<size_t>(index)] = ok ? PipelinePrepared : PipelineMissing;
                }
                g_app->pipeline_cv.notify_all();
                g_app->pipeline_free_cv.notify_one();
            }
        });
    }

    g_app->gpu_upload_thread = std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        while (!g_app->stop.load())
        {
            if (ShouldThrottleCudaUpload())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }

            std::shared_ptr<CudaDwabPreparedFrame> frame;
            int slot_id = -1;
            int index = -1;
            {
                std::unique_lock lock(g_app->pipeline_mutex);
                g_app->pipeline_cv.wait_for(lock, std::chrono::milliseconds(2), [&] {
                    return g_app->stop.load() || FindPipelineUploadJobLocked() >= 0;
                });
                if (g_app->stop.load())
                    break;
                index = FindPipelineUploadJobLocked();
                if (index < 0)
                {
                    ReleaseOneStalePreparedFrameLocked();
                    g_app->pipeline_free_cv.notify_one();
                    continue;
                }
                if (!g_app->pipeline_failed[static_cast<size_t>(index)])
                {
                    frame = std::move(g_app->pipeline_prepared[static_cast<size_t>(index)]);
                    slot_id = g_app->pipeline_prepared_slot[static_cast<size_t>(index)];
                    g_app->pipeline_prepared_slot[static_cast<size_t>(index)] = -1;
                }
                g_app->pipeline_ready[static_cast<size_t>(index)] = PipelineUploading;
                g_app->pipeline_failed[static_cast<size_t>(index)] = 0;
            }

            if (!frame)
                continue;

            WaitForUploadPacingSlot();
            if (g_app->stop.load())
                break;

            const auto gpu_started = std::chrono::high_resolution_clock::now();
            std::wstring upload_error;
            if (UploadPreparedFrameToRing(index, *frame, &upload_error))
            {
                const double gpu_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::high_resolution_clock::now() - gpu_started).count();
                g_app->pipeline_last_gpu_ms = gpu_ms;
                g_app->pipeline_total_gpu_ms = g_app->pipeline_total_gpu_ms.load() + gpu_ms;
                ++g_app->pipeline_uploaded_count;
            }
            else
            {
                {
                    {
                        std::scoped_lock lock(g_app->pipeline_mutex);
                        g_app->pipeline_prepared[static_cast<size_t>(index)] = frame;
                        g_app->pipeline_prepared_slot[static_cast<size_t>(index)] = slot_id;
                        g_app->pipeline_ready[static_cast<size_t>(index)] = PipelinePrepared;
                    }
                    g_app->pipeline_cv.notify_all();
                    std::this_thread::sleep_for(upload_error == L"CUDA upload texture ring is busy."
                        ? std::chrono::milliseconds(1)
                        : std::chrono::milliseconds(3));
                    continue;
                }
            }

            {
                std::scoped_lock lock(g_app->pipeline_mutex);
                if (slot_id >= 0)
                    ReturnPipelineSlotLocked(slot_id);
                g_app->pipeline_ready[static_cast<size_t>(index)] = PipelineMissing;
            }
            frame.reset();
            g_app->pipeline_free_cv.notify_one();
        }
    });
}

void StartDecodeThread()
{
    g_app->decode_thread = std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        g_app->core.DecodeToCompletion(false);
    });
}

void StartUploadThread()
{
    g_app->upload_thread = std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        const int total = static_cast<int>(g_app->probe.files.size());
        while (!g_app->stop)
        {
            if (total <= 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            if (g_app->playing.load())
            {
                const int window = ActiveWindowSize();
                const int resident_ahead = CountForwardResident(g_app->current_frame.load(), window);
                const int safe_runway = std::min(window, std::max(24, g_app->fps.load() / 2));
                if (window > 0 && resident_ahead >= safe_runway)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                    continue;
                }
            }

            const int preferred = g_app->upload_cursor.exchange(-1);
            int burst_remaining = g_app->upload_burst_remaining.exchange(0);
            if (preferred >= 0)
            {
                burst_remaining = std::max(1, burst_remaining);
                int frame = preferred % total;
                while (!g_app->stop && burst_remaining > 0)
                {
                    if (!g_app->core.IsReady(frame) || !UploadFrameToRing(frame))
                    {
                        g_app->upload_cursor = frame;
                        g_app->upload_burst_remaining = burst_remaining;
                        break;
                    }
                    frame = (frame + 1) % total;
                    --burst_remaining;
                }
            }

            UploadNextMissingInWindow();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
}

void StartPlaybackThread()
{
    g_app->playback_thread = std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        LARGE_INTEGER freq {};
        QueryPerformanceFrequency(&freq);
        LARGE_INTEGER next_tick {};
        QueryPerformanceCounter(&next_tick);
        LARGE_INTEGER last_present {};
        bool have_last_present = false;

        while (!g_app->stop)
        {
            if (!g_app->playing)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                QueryPerformanceCounter(&next_tick);
                have_last_present = false;
                continue;
            }

            const int total = static_cast<int>(g_app->probe.files.size());
            if (total <= 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }

            const int current_frame = g_app->current_frame.load();
            if (!g_app->cuda_pipeline && current_frame >= total - kSeamPrimeCount)
                RequestUploadFrom(0, kSeamPrimeCount);

            const int runway = CountForwardResident(current_frame, ActiveWindowSize());
            if (!g_app->cuda_pipeline && !g_app->decode_paused_for_playback.load() && runway >= kDecodePauseRunway)
            {
                g_app->core.SetDecodePaused(true);
                g_app->decode_paused_for_playback = true;
            }
            else if (!g_app->cuda_pipeline && g_app->decode_paused_for_playback.load() && runway <= kDecodeResumeRunway)
            {
                g_app->core.SetDecodePaused(false);
                g_app->decode_paused_for_playback = false;
            }

            const double frame_ms = 1000.0 / static_cast<double>(std::max(1, g_app->fps.load()));
            const LONGLONG frame_ticks = std::max<LONGLONG>(
                1,
                static_cast<LONGLONG>((frame_ms / 1000.0) * static_cast<double>(freq.QuadPart)));

            LARGE_INTEGER now {};
            QueryPerformanceCounter(&now);
            if (now.QuadPart < next_tick.QuadPart)
            {
                const LONGLONG remaining = next_tick.QuadPart - now.QuadPart;
                if (remaining > freq.QuadPart / 250)
                    Sleep(1);
                else
                    Sleep(0);
                continue;
            }

            const int next_frame = (current_frame + 1) % total;
            if (RenderFrameIfResident(next_frame))
            {
                LARGE_INTEGER after_present {};
                QueryPerformanceCounter(&after_present);
                if (have_last_present)
                {
                    const LONGLONG interval_ticks = after_present.QuadPart - last_present.QuadPart;
                    if (interval_ticks > (frame_ticks * 3) / 2)
                    {
                        const int missed = static_cast<int>(interval_ticks / frame_ticks) - 1;
                        g_app->playback_drops += std::max(1, missed);
                    }
                }
                last_present = after_present;
                have_last_present = true;
                g_app->current_frame = next_frame;
                if (g_app->cuda_pipeline)
                {
                    g_app->pipeline_cv.notify_all();
                    g_app->pipeline_free_cv.notify_all();
                }
            }
            else if (!g_app->cuda_pipeline)
            {
                ++g_app->playback_drops;
                RequestUploadFrom(next_frame, kSeamPrimeCount);
            }
            else
            {
                ++g_app->playback_drops;
                g_app->pipeline_cv.notify_all();
                g_app->pipeline_free_cv.notify_all();
            }

            next_tick.QuadPart += frame_ticks;
            LARGE_INTEGER schedule_now {};
            QueryPerformanceCounter(&schedule_now);
            if (next_tick.QuadPart < schedule_now.QuadPart)
                next_tick.QuadPart = schedule_now.QuadPart + frame_ticks;
        }
    });
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_SIZE:
        if (g_app && g_app->renderer)
            g_app->renderer->Resize(static_cast<uint32_t>(LOWORD(lParam)), static_cast<uint32_t>(HIWORD(lParam)));
        return 0;

    case WM_KEYDOWN:
        if (!g_app) return 0;
        switch (wParam)
        {
        case VK_SPACE:
        {
            const bool play = !g_app->playing.load();
            g_app->playing = play;
            if (play)
            {
                g_app->playback_drops = 0;
                g_app->upload_throttled = false;
            }
            if (g_app->cuda_pipeline)
            {
                g_app->auto_play_enabled = false;
                g_app->auto_play_started = true;
                g_app->pipeline_cv.notify_all();
                g_app->pipeline_free_cv.notify_all();
            }
            if (!play)
            {
                g_app->core.SetDecodePaused(false);
                g_app->decode_paused_for_playback = false;
            }
            if (play && !g_app->probe.files.empty())
            {
                const int total = static_cast<int>(g_app->probe.files.size());
                const int frame = ((g_app->current_frame.load() % total) + total) % total;
                if (!g_app->cuda_pipeline)
                {
                    RequestUploadFrom(frame, kSeamPrimeCount);
                    PrimeFrames(frame, std::min(total, 8));
                }
                RenderFrameIfResident(frame);
            }
            return 0;
        }
        case VK_LEFT:
            if (!g_app->probe.files.empty())
            {
                const int total = static_cast<int>(g_app->probe.files.size());
                const int frame = (g_app->current_frame.load() - 1 + total) % total;
                g_app->current_frame = frame;
                if (g_app->cuda_pipeline)
                {
                    g_app->pipeline_cv.notify_all();
                    g_app->pipeline_free_cv.notify_all();
                }
                if (!g_app->cuda_pipeline)
                {
                    RequestUploadFrom(frame, kSeamPrimeCount);
                    UploadFrameToRing(frame);
                }
                RenderFrameIfResident(frame);
            }
            return 0;
        case VK_RIGHT:
            if (!g_app->probe.files.empty())
            {
                const int total = static_cast<int>(g_app->probe.files.size());
                const int frame = (g_app->current_frame.load() + 1) % total;
                g_app->current_frame = frame;
                if (g_app->cuda_pipeline)
                {
                    g_app->pipeline_cv.notify_all();
                    g_app->pipeline_free_cv.notify_all();
                }
                if (!g_app->cuda_pipeline)
                {
                    RequestUploadFrom(frame, kSeamPrimeCount);
                    UploadFrameToRing(frame);
                }
                RenderFrameIfResident(frame);
            }
            return 0;
        case '1':
            g_app->fps = 24;
            return 0;
        case '2':
            g_app->fps = 30;
            return 0;
        case '3':
            g_app->fps = 60;
            return 0;
        case 'C':
            if (g_app->renderer)
            {
                g_app->renderer->SetDisplayTransform(
                    NextDisplayTransform(g_app->renderer->GetDisplayTransform()));
                RenderFrameIfResident(g_app->current_frame.load());
                SetWindowTextW(hwnd, BuildTitle().c_str());
            }
            return 0;
        case VK_ESCAPE:
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;

    case WM_TIMER:
        if (wParam == TIMER_TITLE)
        {
            if (g_app && g_app->cuda_pipeline && !g_app->playing.load())
            {
                RenderFrameIfResident(g_app->current_frame.load());
                if (g_app->auto_play_enabled.load() && !g_app->auto_play_started.load())
                {
                    const int threshold = AutoPlayThreshold();
                    if (threshold > 0 && CountForwardResident(g_app->current_frame.load(), threshold) >= threshold)
                    {
                        g_app->auto_play_started = true;
                        g_app->playing = true;
                        g_app->pipeline_cv.notify_all();
                        g_app->pipeline_free_cv.notify_all();
                    }
                }
            }
            SetWindowTextW(hwnd, BuildTitle().c_str());
        }
        return 0;

    case WM_PAINT:
    {
        PAINTSTRUCT ps {};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_DESTROY:
        if (g_app)
        {
            g_app->stop = true;
            g_app->playing = false;
            KillTimer(hwnd, TIMER_TITLE);
            g_app->pipeline_cv.notify_all();
            g_app->pipeline_free_cv.notify_all();
            for (auto& thread : g_app->prepare_threads)
            {
                if (thread.joinable())
                    thread.join();
            }
            if (g_app->gpu_upload_thread.joinable())
                g_app->gpu_upload_thread.join();
            if (g_app->decode_thread.joinable())
                g_app->decode_thread.join();
            if (g_app->upload_thread.joinable())
                g_app->upload_thread.join();
            if (g_app->playback_thread.joinable())
                g_app->playback_thread.join();
            if (g_app->renderer)
                g_app->renderer->Shutdown();
        }
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmd_line, int show_cmd)
{
    std::filesystem::path folder = cmd_line;
    if (folder.empty())
        folder = L"E:\\ExrPlayer\\TestFootage\\Front";

    timeBeginPeriod(1);
    g_app = std::make_unique<AppState>();
    QueryPerformanceFrequency(&g_app->qpc_frequency);
    QueryPerformanceCounter(&g_app->fps_sample_start);

    WNDCLASSW wc {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"ExrMinimalSimpleWindow";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowW(
        wc.lpszClassName,
        L"Simple Player",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1400,
        900,
        nullptr,
        nullptr,
        instance,
        nullptr);
    if (!hwnd)
        return 1;

    g_app->hwnd = hwnd;
    std::wstring error;
    g_app->renderer = std::make_unique<D3D11Renderer>();
    if (!g_app->renderer->Initialize(hwnd, error))
    {
        MessageBoxW(hwnd, error.c_str(), L"Simple Player", MB_ICONERROR);
        DestroyWindow(hwnd);
        timeEndPeriod(1);
        return 2;
    }

    PlaybackCoreOptions core_options {};
    core_options.workers = 1;
    core_options.prefer_cuda = true;
    core_options.exposure = 0.0f;
    core_options.startup_runway = 12;
    if (!g_app->core.Open(folder, core_options, error))
    {
        MessageBoxW(hwnd, error.c_str(), L"Simple Player", MB_ICONERROR);
        DestroyWindow(hwnd);
        timeEndPeriod(1);
        return 3;
    }

    g_app->probe = g_app->core.Probe();
    g_app->renderer->ConfigureFrameCapacity(
        g_app->probe.first_frame.width,
        g_app->probe.first_frame.height,
        g_app->probe.files.size(),
        ChooseTextureCapacityHint());
    g_app->slot_count = g_app->renderer->FrameCapacity();
    g_app->slot_to_frame.assign(g_app->slot_count, -1);
    g_app->frame_map_count = g_app->probe.files.size();
    g_app->frame_to_slot_fast = std::make_unique<std::atomic<int>[]>(g_app->frame_map_count);
    g_app->slot_to_frame_fast = std::make_unique<std::atomic<int>[]>(g_app->slot_count);
    for (size_t i = 0; i < g_app->frame_map_count; ++i)
        g_app->frame_to_slot_fast[i].store(-1, std::memory_order_relaxed);
    for (size_t i = 0; i < g_app->slot_count; ++i)
        g_app->slot_to_frame_fast[i].store(-1, std::memory_order_relaxed);

    ShowWindow(hwnd, show_cmd);
    UpdateWindow(hwnd);

    if (g_app->cuda_pipeline)
        StartCudaPipeline();
    else
    {
        StartDecodeThread();
        StartUploadThread();
    }
    StartPlaybackThread();
    SetTimer(hwnd, TIMER_TITLE, 250, nullptr);

    const auto started = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1500))
    {
        if (!g_app->cuda_pipeline)
            PrimeFrames(0, std::min<int>(static_cast<int>(g_app->probe.files.size()), 8));
        if (RenderFrameIfResident(0))
        {
            g_app->current_frame = 0;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }

    MSG msg {};
    while (GetMessageW(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    timeEndPeriod(1);
    return 0;
}
