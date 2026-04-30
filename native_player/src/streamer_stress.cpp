#include "cuda_dwab_decoder.h"
#include "d3d11_renderer.h"
#include "dwab_stream_protocol.h"
#include "sequence_probe.h"

#include <windows.h>
#include <mmsystem.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <cwctype>
#include <thread>
#include <vector>

namespace
{
constexpr bool kUseCudaD3DInteropUpload = true;

enum FrameState : uint8_t { Missing = 0, Preparing = 1, Prepared = 2, Uploading = 3 };

struct State
{
    D3D11Renderer renderer;
    SequenceProbeResult probe;
    std::vector<int> frame_to_slot;
    std::vector<int> slot_to_frame;
    std::vector<uint8_t> states;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> prepared;
    std::vector<int> prepared_slot;
    std::vector<int> upload_retries;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> slots;
    std::vector<int> free_slots;
    std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable free_cv;
    std::atomic<bool> stop { false };
    std::atomic<bool> playback_started { false };
    std::atomic<int> current { 0 };
    std::atomic<int> drops { 0 };
    std::atomic<int> miss_drops { 0 };
    std::atomic<int> timing_drops { 0 };
    std::atomic<int> uploads { 0 };
    std::atomic<int> fallbacks { 0 };
    std::atomic<int> prepares { 0 };
    std::atomic<double> last_prepare_ms { 0.0 };
    std::atomic<double> last_upload_ms { 0.0 };
    std::atomic<int> present_epoch { 0 };
    std::mutex present_mutex;
    std::condition_variable present_cv;
    size_t capacity = 0;
    HANDLE shared_mapping = nullptr;
    dwab_stream::SharedState* shared = nullptr;
    uint64_t upload_serial = 0;
};

State g;

int Wrap(int frame)
{
    const int total = static_cast<int>(g.probe.files.size());
    if (total <= 0) return 0;
    const int wrapped = frame % total;
    return wrapped < 0 ? wrapped + total : wrapped;
}

int ForwardDistance(int from, int to)
{
    const int total = static_cast<int>(g.probe.files.size());
    return (Wrap(to) - Wrap(from) + total) % total;
}

int Window()
{
    return std::min<int>(static_cast<int>(g.probe.files.size()), std::max<int>(1, static_cast<int>(g.capacity) - 4));
}

int SlotForFrameLocked(int frame)
{
    if (frame < 0 || static_cast<size_t>(frame) >= g.frame_to_slot.size()) return -1;
    const int slot = g.frame_to_slot[static_cast<size_t>(frame)];
    if (slot < 0 || static_cast<size_t>(slot) >= g.slot_to_frame.size()) return -1;
    return g.slot_to_frame[static_cast<size_t>(slot)] == frame ? slot : -1;
}

bool IsResident(int frame)
{
    std::scoped_lock lock(g.mutex);
    const int slot = SlotForFrameLocked(frame);
    return slot >= 0 && g.renderer.IsSlotReady(static_cast<size_t>(slot));
}

int CountForwardResident(int start, int max_count)
{
    int count = 0;
    const int total = static_cast<int>(g.probe.files.size());
    for (int offset = 0; offset < max_count; ++offset)
    {
        const int frame = (Wrap(start) + offset) % total;
        if (!IsResident(frame))
            break;
        ++count;
    }
    return count;
}

int AcquireSlotLocked(int frame)
{
    const int existing = SlotForFrameLocked(frame);
    if (existing >= 0) return existing;
    for (size_t i = 0; i < g.slot_to_frame.size(); ++i)
        if (g.slot_to_frame[i] < 0) return static_cast<int>(i);

    int best = -1;
    int best_dist = -1;
    const int current = g.current.load();
    const int window = Window();
    for (size_t i = 0; i < g.slot_to_frame.size(); ++i)
    {
        const int resident = g.slot_to_frame[i];
        const int dist = ForwardDistance(current, resident);
        if (dist < window) continue;
        if (dist > best_dist)
        {
            best_dist = dist;
            best = static_cast<int>(i);
        }
    }
    if (best >= 0) return best;
    return static_cast<int>(g.slot_to_frame.size() - 1);
}

void RetireSlotLocked(int slot)
{
    if (slot < 0 || static_cast<size_t>(slot) >= g.slot_to_frame.size()) return;
    const int old = g.slot_to_frame[static_cast<size_t>(slot)];
    if (old >= 0 && static_cast<size_t>(old) < g.frame_to_slot.size())
        g.frame_to_slot[static_cast<size_t>(old)] = -1;
    g.slot_to_frame[static_cast<size_t>(slot)] = -1;
}

void PublishLocked(int slot, int frame)
{
    RetireSlotLocked(slot);
    g.slot_to_frame[static_cast<size_t>(slot)] = frame;
    g.frame_to_slot[static_cast<size_t>(frame)] = slot;
    if (g.shared && slot >= 0 && static_cast<uint32_t>(slot) < dwab_stream::kMaxSlots)
    {
        auto& shared_slot = g.shared->slots[static_cast<size_t>(slot)];
        shared_slot.frame_index = frame;
        shared_slot.ready = 1;
        shared_slot.upload_serial = ++g.upload_serial;
    }
}

void CopyWideTruncated(wchar_t* dst, size_t capacity, const std::wstring& src)
{
    if (!dst || capacity == 0)
        return;

    const size_t count = std::min(capacity - 1, src.size());
    wmemcpy(dst, src.c_str(), count);
    dst[count] = L'\0';
}

std::wstring MakeStreamName(const std::filesystem::path& folder)
{
    std::wstring name = folder.filename().wstring();
    if (name.empty())
        name = L"default";
    for (wchar_t& ch : name)
    {
        if (!std::iswalnum(ch))
            ch = L'_';
    }
    return L"Local\\DwabStream_" + name;
}

void UpdateSharedStats(dwab_stream::StreamState state)
{
    if (!g.shared)
        return;

    int resident = 0;
    {
        std::scoped_lock lock(g.mutex);
        for (size_t i = 0; i < g.slot_to_frame.size(); ++i)
        {
            const bool ready = g.slot_to_frame[i] >= 0 && g.renderer.IsSlotReady(i);
            if (i < dwab_stream::kMaxSlots)
            {
                g.shared->slots[i].frame_index = ready ? g.slot_to_frame[i] : -1;
                g.shared->slots[i].ready = ready ? 1u : 0u;
            }
            if (ready)
                ++resident;
        }
    }

    g.shared->state = static_cast<uint32_t>(state);
    g.shared->uploads = static_cast<uint64_t>(g.uploads.load());
    g.shared->prepares = static_cast<uint64_t>(g.prepares.load());
    g.shared->fallbacks = static_cast<uint64_t>(g.fallbacks.load());
    g.shared->drops = static_cast<uint64_t>(g.drops.load());
    g.shared->current_frame = g.current.load();
    g.shared->resident_count = resident;
    g.shared->active_window = Window();
    g.shared->last_prepare_ms = g.last_prepare_ms.load();
    g.shared->last_upload_ms = g.last_upload_ms.load();
}

bool InitializeSharedState(const std::wstring& stream_name, const std::filesystem::path& folder, std::wstring& error)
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
        stream_name.c_str());
    if (!g.shared_mapping)
    {
        error = L"CreateFileMappingW failed.";
        return false;
    }

    g.shared = static_cast<dwab_stream::SharedState*>(MapViewOfFile(
        g.shared_mapping,
        FILE_MAP_ALL_ACCESS,
        0,
        0,
        sizeof(dwab_stream::SharedState)));
    if (!g.shared)
    {
        error = L"MapViewOfFile failed.";
        CloseHandle(g.shared_mapping);
        g.shared_mapping = nullptr;
        return false;
    }

    *g.shared = dwab_stream::SharedState {};
    g.shared->width = static_cast<uint32_t>(std::max(0, g.probe.first_frame.width));
    g.shared->height = static_cast<uint32_t>(std::max(0, g.probe.first_frame.height));
    g.shared->frame_count = static_cast<uint32_t>(g.probe.files.size());
    g.shared->slot_count = static_cast<uint32_t>(std::min<size_t>(g.capacity, dwab_stream::kMaxSlots));
    g.shared->direct_gpu_textures = kUseCudaD3DInteropUpload ? 1u : 0u;
    CopyWideTruncated(g.shared->stream_name, dwab_stream::kMaxNameChars, stream_name);
    CopyWideTruncated(g.shared->sequence_path, dwab_stream::kMaxPathChars, folder.wstring());
    return true;
}

void ShutdownSharedState()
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

int FindPrepareJobLocked()
{
    const int total = static_cast<int>(g.probe.files.size());
    const int current = g.current.load();
    for (int offset = 0; offset < Window(); ++offset)
    {
        const int frame = (current + offset) % total;
        if (SlotForFrameLocked(frame) >= 0) continue;
        if (g.states[static_cast<size_t>(frame)] == Missing)
        {
            g.states[static_cast<size_t>(frame)] = Preparing;
            return frame;
        }
    }
    return -1;
}

int FindUploadJobLocked()
{
    const int total = static_cast<int>(g.probe.files.size());
    const int current = g.current.load();
    for (int offset = 0; offset < Window(); ++offset)
    {
        const int frame = (current + offset) % total;
        if (g.states[static_cast<size_t>(frame)] == Prepared)
            return frame;
    }
    return -1;
}

void PrepareWorker()
{
    while (!g.stop.load())
    {
        int slot_id = -1;
        int frame_index = -1;
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        {
            std::unique_lock lock(g.mutex);
            g.free_cv.wait(lock, [] { return g.stop.load() || !g.free_slots.empty(); });
            if (g.stop.load()) return;
            slot_id = g.free_slots.back();
            g.free_slots.pop_back();
            frame = g.slots[static_cast<size_t>(slot_id)];
            frame_index = FindPrepareJobLocked();
            if (frame_index < 0)
                g.free_slots.push_back(slot_id);
        }
        if (frame_index < 0)
        {
            g.free_cv.notify_one();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        std::wstring error;
        const bool ok = PrepareDwabFrameCudaInput(g.probe.files[static_cast<size_t>(frame_index)], 1, *frame, error);
        {
            std::scoped_lock lock(g.mutex);
            if (ok)
            {
                g.last_prepare_ms = frame->prepare_ms;
                g.prepared[static_cast<size_t>(frame_index)] = frame;
                g.prepared_slot[static_cast<size_t>(frame_index)] = slot_id;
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

void UploadWorker()
{
    bool upload_throttled = false;
    while (!g.stop.load())
    {
        if (g.playback_started.load())
        {
            const int window = Window();
            const int runway = CountForwardResident(g.current.load(), window);
            const int high_water = std::max(1, window - 4);
            const int low_water = std::max(1, window - 16);
            if (upload_throttled)
            {
                if (runway <= low_water)
                    upload_throttled = false;
            }
            else if (runway >= high_water)
            {
                upload_throttled = true;
            }
            if (upload_throttled)
            {
                Sleep(1);
                continue;
            }
        }

        int frame_index = -1;
        int prep_slot = -1;
        int render_slot = -1;
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        {
            std::unique_lock lock(g.mutex);
            g.cv.wait_for(lock, std::chrono::milliseconds(2), [] { return g.stop.load() || FindUploadJobLocked() >= 0; });
            if (g.stop.load()) return;
            frame_index = FindUploadJobLocked();
            if (frame_index < 0) continue;
            frame = std::move(g.prepared[static_cast<size_t>(frame_index)]);
            prep_slot = g.prepared_slot[static_cast<size_t>(frame_index)];
            g.prepared_slot[static_cast<size_t>(frame_index)] = -1;
            g.states[static_cast<size_t>(frame_index)] = Uploading;
            render_slot = AcquireSlotLocked(frame_index);
        }
        if (!frame) continue;

        if (g.playback_started.load())
        {
            const int seen_epoch = g.present_epoch.load(std::memory_order_acquire);
            std::unique_lock present_lock(g.present_mutex);
            g.present_cv.wait_for(present_lock, std::chrono::milliseconds(20), [&] {
                return g.stop.load() ||
                    !g.playback_started.load() ||
                    g.present_epoch.load(std::memory_order_acquire) != seen_epoch;
            });
            if (g.stop.load())
                return;
        }

        const auto upload_started = std::chrono::high_resolution_clock::now();
        std::wstring error;
        bool ok = false;
        if constexpr (kUseCudaD3DInteropUpload)
        {
            ok = g.renderer.UploadPreparedCudaToSlot(
                static_cast<size_t>(render_slot),
                static_cast<size_t>(frame_index),
                *frame,
                error);
            if (!ok)
            {
                DecodedFrame decoded;
                std::wstring fallback_error;
                ok =
                    ReconstructPreparedDwabFrameCuda(*frame, false, decoded, fallback_error) &&
                    g.renderer.UploadToSlot(static_cast<size_t>(render_slot), static_cast<size_t>(frame_index), decoded, fallback_error);
                if (ok)
                {
                    error.clear();
                    ++g.fallbacks;
                }
                else if (!fallback_error.empty())
                    error += L" | fallback: " + fallback_error;
            }
        }
        else
        {
            DecodedFrame decoded;
            ok =
                ReconstructPreparedDwabFrameCuda(*frame, false, decoded, error) &&
                g.renderer.UploadToSlot(static_cast<size_t>(render_slot), static_cast<size_t>(frame_index), decoded, error);
        }
        {
            std::scoped_lock lock(g.mutex);
            if (ok)
            {
                PublishLocked(render_slot, frame_index);
                g.last_upload_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::high_resolution_clock::now() - upload_started).count();
                ++g.uploads;
            }
            else
            {
                const int retries = ++g.upload_retries[static_cast<size_t>(frame_index)];
                if (retries <= 20)
                {
                    g.prepared[static_cast<size_t>(frame_index)] = frame;
                    g.prepared_slot[static_cast<size_t>(frame_index)] = prep_slot;
                    g.states[static_cast<size_t>(frame_index)] = Prepared;
                    prep_slot = -1;
                }
                else
                {
                    std::wcerr << L"upload failed " << frame_index << L" after retries: " << error << L"\n";
                    g.stop = true;
                }
            }
            if (ok)
                g.upload_retries[static_cast<size_t>(frame_index)] = 0;
            if (prep_slot >= 0)
                g.free_slots.push_back(prep_slot);
            if (ok)
                g.states[static_cast<size_t>(frame_index)] = Missing;
        }
        g.free_cv.notify_one();
        g.cv.notify_all();
        if (!ok)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}

int wmain(int argc, wchar_t** argv)
{
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const std::filesystem::path folder = argc > 1 ? argv[1] : L"E:\\ExrPlayer\\TestFootage\\Front";
    bool serve = false;
    int loops = 3;
    int transform_mode = 0;
    std::wstring explicit_stream_name;
    for (int i = 2; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--serve")
        {
            serve = true;
            loops = 0;
        }
        else if (arg == L"--name" && i + 1 < argc)
        {
            explicit_stream_name = argv[++i];
        }
        else if (arg == L"--transform" && i + 1 < argc)
        {
            transform_mode = std::clamp(_wtoi(argv[++i]), 0, 2);
        }
        else
        {
            loops = std::max(1, _wtoi(arg.c_str()));
        }
    }
    std::wstring error;
    if (!ProbeSequenceFolder(folder, g.probe, error))
    {
        std::wcerr << L"probe failed: " << error << L"\n";
        timeEndPeriod(1);
        return 2;
    }

    WNDCLASSW wc {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"StreamerStressWindow";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"stress", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd)
    {
        timeEndPeriod(1);
        return 3;
    }
    if (!g.renderer.Initialize(hwnd, error))
    {
        std::wcerr << L"renderer failed: " << error << L"\n";
        timeEndPeriod(1);
        return 4;
    }
    g.renderer.SetDisplayTransform(static_cast<D3D11Renderer::DisplayTransform>(transform_mode));
    g.renderer.ConfigureFrameCapacity(g.probe.first_frame.width, g.probe.first_frame.height, g.probe.files.size(), 112);
    g.capacity = g.renderer.FrameCapacity();
    g.frame_to_slot.assign(g.probe.files.size(), -1);
    g.slot_to_frame.assign(g.capacity, -1);
    g.states.assign(g.probe.files.size(), Missing);
    g.prepared.assign(g.probe.files.size(), {});
    g.prepared_slot.assign(g.probe.files.size(), -1);
    g.upload_retries.assign(g.probe.files.size(), 0);
    const int prep_slots = 24;
    for (int i = 0; i < prep_slots; ++i)
    {
        g.slots.push_back(std::make_shared<CudaDwabPreparedFrame>());
        g.free_slots.push_back(i);
    }

    const std::wstring stream_name = explicit_stream_name.empty() ? MakeStreamName(folder) : explicit_stream_name;
    if (!InitializeSharedState(stream_name, folder, error))
    {
        std::wcerr << L"shared state failed: " << error << L"\n";
        g.renderer.Shutdown();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        timeEndPeriod(1);
        return 5;
    }
    std::wcout << L"dwab stream shared memory: " << stream_name << L"\n";

    std::vector<std::thread> workers;
    for (int i = 0; i < 12; ++i)
        workers.emplace_back(PrepareWorker);
    std::thread uploader(UploadWorker);

    const int threshold = std::min<int>(static_cast<int>(g.capacity) - 4, static_cast<int>(g.probe.files.size()));
    const auto wait_start = std::chrono::steady_clock::now();
    auto last_progress = wait_start;
    while (CountForwardResident(0, threshold) < threshold)
    {
        UpdateSharedStats(dwab_stream::StreamState::Caching);
        const auto now = std::chrono::steady_clock::now();
        if (now - last_progress > std::chrono::seconds(2))
        {
            std::wcerr << L"startup resident=" << CountForwardResident(0, threshold)
                << L"/" << threshold
                << L" uploads=" << g.uploads.load()
                << L" prepares=" << g.prepares.load()
                << L"\n";
            last_progress = now;
        }
        if (std::chrono::steady_clock::now() - wait_start > std::chrono::seconds(60))
        {
            std::wcerr << L"startup cache timeout\n";
            g.stop = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    LARGE_INTEGER freq {};
    QueryPerformanceFrequency(&freq);
    const LONGLONG frame_ticks = freq.QuadPart / 60;
    LARGE_INTEGER next_tick {};
    LARGE_INTEGER last_present {};
    bool have_last = false;
    QueryPerformanceCounter(&next_tick);

    const int total = static_cast<int>(g.probe.files.size());
    const int target_frames = serve ? INT_MAX : total * loops;
    g.playback_started = true;
    for (int i = 0; i < target_frames && !g.stop.load();)
    {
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

        const int next_frame = (g.current.load() + 1) % total;
        int slot = -1;
        {
            std::scoped_lock lock(g.mutex);
            slot = SlotForFrameLocked(next_frame);
        }
        if (slot >= 0 && g.renderer.IsSlotReady(static_cast<size_t>(slot)))
        {
            g.renderer.RenderSlot(static_cast<size_t>(slot));
            LARGE_INTEGER after {};
            QueryPerformanceCounter(&after);
            if (have_last && after.QuadPart - last_present.QuadPart > (frame_ticks * 3) / 2)
            {
                ++g.drops;
                ++g.timing_drops;
            }
            last_present = after;
            have_last = true;
            g.current = next_frame;
            g.present_epoch.fetch_add(1, std::memory_order_acq_rel);
            if (g.shared)
            {
                g.shared->current_frame = next_frame;
                g.shared->present_serial++;
            }
            g.present_cv.notify_all();
            if (!serve || i < INT_MAX - 1)
                ++i;
            g.cv.notify_all();
            g.free_cv.notify_all();
        }
        else
        {
            ++g.drops;
            ++g.miss_drops;
            g.cv.notify_all();
            g.free_cv.notify_all();
        }
        if ((i & 15) == 0)
            UpdateSharedStats(dwab_stream::StreamState::Playing);
        next_tick.QuadPart += frame_ticks;
        QueryPerformanceCounter(&now);
        if (next_tick.QuadPart < now.QuadPart)
            next_tick.QuadPart = now.QuadPart + frame_ticks;
    }

    g.stop = true;
    g.cv.notify_all();
    g.free_cv.notify_all();
    g.present_cv.notify_all();
    for (auto& worker : workers)
        worker.join();
    uploader.join();

    g.renderer.Shutdown();
    UpdateSharedStats(dwab_stream::StreamState::Stopped);
    ShutdownSharedState();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    std::wcout << L"stress frames=" << target_frames
        << L" uploads=" << g.uploads.load()
        << L" fallbacks=" << g.fallbacks.load()
        << L" prepares=" << g.prepares.load()
        << L" drops=" << g.drops.load()
        << L" miss=" << g.miss_drops.load()
        << L" timing=" << g.timing_drops.load()
        << L"\n";
    const int exit_code = g.drops.load() == 0 ? 0 : 1;
    timeEndPeriod(1);
    return exit_code;
}
