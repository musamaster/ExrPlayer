#include "d3d11_renderer.h"
#include "playback_core.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
constexpr UINT_PTR TIMER_TITLE = 1;

struct AppState
{
    HWND hwnd = nullptr;
    std::unique_ptr<D3D11Renderer> renderer;
    PlaybackCore core;
    SequenceProbeResult probe;
    std::thread upload_thread;
    std::thread playback_thread;
    std::mutex mutex;
    std::mutex upload_mutex;
    std::mutex residency_mutex;
    std::condition_variable cv;
    std::atomic<bool> stop { false };
    std::atomic<bool> playing { false };
    std::atomic<bool> playback_reset { false };
    std::atomic<int> current_frame { 0 };
    std::atomic<int> displayed_frame { 0 };
    std::atomic<bool> preload_complete { false };
    std::thread preload_thread;
    std::atomic<int> fps { 60 };
    int gpu_slot_budget = 0;
    int gpu_window_ahead = 0;
    int gpu_window_behind = 0;
    int seam_window = 0;
    int decode_window_ahead = 0;
    int decode_window_behind = 0;
    int decode_backfill_batch = 0;
    LARGE_INTEGER qpc_frequency {};
    LARGE_INTEGER fps_sample_start {};
    std::atomic<int> presented_frames { 0 };
    std::atomic<double> measured_fps { 0.0 };
    std::vector<int> slot_to_frame;
};

std::unique_ptr<AppState> g_app;
bool UploadFrame(int index);

int CircularDistance(int a, int b, int total)
{
    if (total <= 0) return 0;
    const int diff = std::abs(a - b);
    return std::min(diff, total - diff);
}

int SlotForFrame(int frame_index)
{
    if (!g_app || frame_index < 0 || g_app->slot_to_frame.empty())
        return -1;
    return frame_index % static_cast<int>(g_app->slot_to_frame.size());
}

int GetResidentSlot(int frame_index)
{
    const int slot = SlotForFrame(frame_index);
    if (slot < 0)
        return -1;
    std::scoped_lock lock(g_app->residency_mutex);
    if (g_app->slot_to_frame[static_cast<size_t>(slot)] != frame_index)
        return -1;
    return slot;
}

int CountDecodedRunwayAhead(int center, int max_ahead)
{
    if (!g_app || g_app->probe.files.empty())
        return 0;
    const int total = static_cast<int>(g_app->probe.files.size());
    int ready = 0;
    for (int i = 0; i <= max_ahead && i < total; ++i)
    {
        const int index = (center + i) % total;
        if (!g_app->core.IsReady(index))
            break;
        ++ready;
    }
    return ready;
}

int CountResidentRunwayAhead(int center, int max_ahead)
{
    if (!g_app || g_app->probe.files.empty())
        return 0;
    const int total = static_cast<int>(g_app->probe.files.size());
    int ready = 0;
    for (int i = 0; i <= max_ahead && i < total; ++i)
    {
        const int index = (center + i) % total;
        if (GetResidentSlot(index) < 0)
            break;
        ++ready;
    }
    return ready;
}

std::wstring BuildTitle()
{
    if (!g_app) return L"Minimal EXR Player";

    const auto render_stats = g_app->renderer ? g_app->renderer->GetRenderStats() : D3D11Renderer::RenderStats {};
    const int total = static_cast<int>(g_app->probe.files.size());
    const size_t resident = g_app->renderer ? g_app->renderer->ResidentFrameCount() : 0;
    const int decoded_runway = CountDecodedRunwayAhead(g_app->current_frame.load(), std::max(1, g_app->fps.load()));
    const int resident_runway = CountResidentRunwayAhead(g_app->current_frame.load(), std::max(1, g_app->fps.load()));
    return L"Minimal EXR Player  frame " + std::to_wstring(g_app->displayed_frame.load()) +
        L"  loaded " + std::to_wstring(g_app->core.DecodedCount()) + L"/" + std::to_wstring(total) +
        L"  gpu " + std::to_wstring(resident) + L"/" + std::to_wstring(g_app->gpu_slot_budget) +
        L"  runway d" + std::to_wstring(decoded_runway) + L" g" + std::to_wstring(resident_runway) +
        (g_app->preload_complete.load() ? L"  ready" : L"  preloading") +
        L"  fps " + std::to_wstring(static_cast<int>(g_app->measured_fps.load() + 0.5)) +
        L"/" + std::to_wstring(g_app->fps.load()) +
        L"  present " + std::to_wstring(static_cast<int>(render_stats.last_render_ms + 0.5)) +
        L"/" + std::to_wstring(static_cast<int>(render_stats.avg_render_ms + 0.5)) +
        L"/" + std::to_wstring(static_cast<int>(render_stats.max_render_ms + 0.5)) + L" ms";
}

void UpdateMeasuredFps(const LARGE_INTEGER& now)
{
    if (!g_app) return;
    const double elapsed_ms =
        (static_cast<double>(now.QuadPart - g_app->fps_sample_start.QuadPart) * 1000.0) /
        static_cast<double>(std::max<LONGLONG>(1, g_app->qpc_frequency.QuadPart));
    if (elapsed_ms >= 250.0)
    {
        g_app->measured_fps = (static_cast<double>(g_app->presented_frames.exchange(0)) * 1000.0) / elapsed_ms;
        g_app->fps_sample_start = now;
    }
}

bool UploadFrame(int index)
{
    if (!g_app || !g_app->renderer) return false;
    if (index < 0 || static_cast<size_t>(index) >= g_app->probe.files.size())
        return false;
    if (GetResidentSlot(index) >= 0)
        return true;

    std::scoped_lock upload_lock(g_app->upload_mutex);
    if (GetResidentSlot(index) >= 0)
        return true;

    std::wstring error;
    bool ok = g_app->core.WithDecodedFrame(index, [&](const DecodedFrame& frame) {
        const int chosen_slot = SlotForFrame(index);
        if (chosen_slot < 0)
        {
            error = L"No available GPU slot.";
            return false;
        }

        const bool uploaded = g_app->renderer->UploadToSlot(
            static_cast<size_t>(chosen_slot),
            static_cast<size_t>(index),
            frame,
            error);
        if (!uploaded)
            return false;

        {
            std::scoped_lock lock(g_app->residency_mutex);
            g_app->slot_to_frame[static_cast<size_t>(chosen_slot)] = index;
        }
        return true;
    });
    if (!ok)
        return false;
    g_app->core.MarkUploaded(index);
    return true;
}

bool RenderFrame(int index)
{
    if (!g_app || !g_app->renderer) return false;
    if (index < 0 || static_cast<size_t>(index) >= g_app->probe.files.size())
        return false;
    if (!UploadFrame(index))
        return false;

    const int slot = GetResidentSlot(index);
    if (slot < 0)
        return false;

    g_app->renderer->RenderSlot(static_cast<size_t>(slot));
    g_app->displayed_frame = index;
    ++g_app->presented_frames;
    LARGE_INTEGER now {};
    QueryPerformanceCounter(&now);
    UpdateMeasuredFps(now);
    return true;
}

bool PrimeInitialFrame(int index, std::chrono::milliseconds timeout)
{
    if (!g_app) return false;
    g_app->core.RequestForwardWindow(index, std::max(1, g_app->fps.load()));
    const auto started = std::chrono::steady_clock::now();
    while (!g_app->stop && !g_app->core.IsReady(index))
    {
        if (std::chrono::steady_clock::now() - started >= timeout)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return RenderFrame(index);
}

void StartPreloadThread()
{
    g_app->preload_thread = std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        const int total = static_cast<int>(g_app->probe.files.size());
        int backfill_cursor = 0;

        while (!g_app->stop)
        {
            if (!g_app->core.LastError().empty())
            {
                PostMessageW(
                    g_app->hwnd,
                    WM_APP + 1,
                    0,
                    reinterpret_cast<LPARAM>(new std::wstring(g_app->core.LastError())));
                return;
            }

            const int decoded = g_app->core.DecodedCount();
            if (decoded >= total)
            {
                if (!g_app->preload_complete.exchange(true))
                    PostMessageW(g_app->hwnd, WM_APP + 2, 0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }

            const int current = g_app->current_frame.load();
            const bool playing = g_app->playing.load();
            const int decoded_runway = CountDecodedRunwayAhead(current, g_app->decode_window_ahead);
            const int decode_target = playing ? std::max(12, g_app->fps.load()) : g_app->decode_window_ahead;

            if (decoded_runway < decode_target)
            {
                const int runway_start = std::max(0, current - g_app->decode_window_behind);
                const int runway_span = std::min(
                    total - runway_start,
                    g_app->decode_window_behind + g_app->decode_window_ahead + 1);
                g_app->core.RequestForwardWindow(runway_start, runway_span);

                if (current + g_app->decode_window_ahead >= total - 1)
                    g_app->core.RequestForwardWindow(0, std::min(total, g_app->seam_window + g_app->decode_window_ahead));
            }

            if (!playing)
            {
                if (backfill_cursor >= total)
                    backfill_cursor = 0;
                g_app->core.RequestForwardWindow(
                    backfill_cursor,
                    std::min(g_app->decode_backfill_batch, total - backfill_cursor));
                backfill_cursor += g_app->decode_backfill_batch;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(playing ? 28 : 4));
        }
    });
}

void WarmGpuWindow(int center)
{
    if (!g_app || !g_app->renderer) return;
    const int total = static_cast<int>(g_app->probe.files.size());
    if (total <= 0) return;

    auto ensure_hot = [&](int index) {
        index = (index % total + total) % total;
        if (GetResidentSlot(index) < 0)
            UploadFrame(index);
    };

    ensure_hot(center);
    for (int i = 1; i <= g_app->gpu_window_ahead; ++i)
        ensure_hot(center + i);
    for (int i = 1; i <= g_app->gpu_window_behind; ++i)
        ensure_hot(center - i);

    for (int i = 0; i < g_app->seam_window && i < total; ++i)
    {
        ensure_hot(i);
        ensure_hot(total - 1 - i);
    }
}

void WarmGpuWindowBudgeted(int center, int upload_budget)
{
    if (!g_app || !g_app->renderer) return;
    const int total = static_cast<int>(g_app->probe.files.size());
    if (total <= 0) return;

    auto try_hot = [&](int index) {
        index = (index % total + total) % total;
        if (GetResidentSlot(index) >= 0)
            return;
        if (upload_budget > 0 && UploadFrame(index))
            --upload_budget;
    };

    try_hot(center);
    for (int i = 1; i <= g_app->gpu_window_ahead && upload_budget >= 0; ++i)
        try_hot(center + i);
    for (int i = 1; i <= g_app->gpu_window_behind && upload_budget >= 0; ++i)
        try_hot(center - i);

    for (int i = 0; i < g_app->seam_window && i < total && upload_budget >= 0; ++i)
    {
        try_hot(i);
        try_hot(total - 1 - i);
    }
}

void FillForwardRunwayBudgeted(int center, int target_runway, int upload_budget)
{
    if (!g_app || !g_app->renderer || g_app->probe.files.empty())
        return;
    const int total = static_cast<int>(g_app->probe.files.size());
    if (total <= 0 || upload_budget <= 0)
        return;

    for (int i = 0; i < target_runway && i < total && upload_budget > 0; ++i)
    {
        const int index = (center + i) % total;
        if (GetResidentSlot(index) >= 0)
            continue;
        if (UploadFrame(index))
            --upload_budget;
    }

    if (center + target_runway >= total - 1)
    {
        for (int i = 0; i < g_app->seam_window && i < total && upload_budget > 0; ++i)
        {
            if (GetResidentSlot(i) >= 0)
                continue;
            if (UploadFrame(i))
                --upload_budget;
        }
    }
}

void StartUploadThread()
{
    g_app->upload_thread = std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        while (!g_app->stop)
        {
            const int current = g_app->current_frame.load();
            const bool playing = g_app->playing.load();
            const int resident_runway = CountResidentRunwayAhead(current, std::max(1, g_app->fps.load()));
            const int refill_threshold = std::max(24, g_app->fps.load() / 2);
            const int target_runway = std::max(g_app->fps.load() + 12, g_app->gpu_window_ahead);

            if (!playing)
            {
                WarmGpuWindowBudgeted(current, 16);
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
                continue;
            }

            if (resident_runway < refill_threshold)
            {
                FillForwardRunwayBudgeted(current, target_runway, 12);
                std::this_thread::sleep_for(std::chrono::milliseconds(6));
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
        }
    });
}

void StartPlaybackThread()
{
    g_app->playback_thread = std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        LARGE_INTEGER freq {};
        QueryPerformanceFrequency(&freq);
        int local_frame = g_app->current_frame.load();
        LARGE_INTEGER next_tick {};
        QueryPerformanceCounter(&next_tick);

        while (!g_app->stop)
        {
            {
                std::unique_lock lock(g_app->mutex);
                g_app->cv.wait(lock, [] {
                    return g_app->stop.load() || g_app->playing.load() || g_app->playback_reset.load();
                });
            }
            if (g_app->stop)
                return;

            if (g_app->playback_reset.exchange(false))
            {
                local_frame = g_app->current_frame.load();
                QueryPerformanceCounter(&next_tick);
            }

            if (!g_app->playing)
                continue;

            const int total = static_cast<int>(g_app->probe.files.size());
            const double frame_ms = 1000.0 / static_cast<double>(std::max(1, g_app->fps.load()));
            const LONGLONG frame_ticks = std::max<LONGLONG>(
                1,
                static_cast<LONGLONG>((frame_ms / 1000.0) * static_cast<double>(freq.QuadPart)));

            LARGE_INTEGER now {};
            QueryPerformanceCounter(&now);
            if (now.QuadPart < next_tick.QuadPart)
            {
                const LONGLONG remaining_ticks = next_tick.QuadPart - now.QuadPart;
                const double remaining_ms = (static_cast<double>(remaining_ticks) * 1000.0) / static_cast<double>(freq.QuadPart);
                if (remaining_ms > 0.5)
                {
                    std::unique_lock lock(g_app->mutex);
                    g_app->cv.wait_for(
                        lock,
                        std::chrono::milliseconds(std::max(1, static_cast<int>(remaining_ms) - 1)),
                        [] { return g_app->stop.load() || !g_app->playing.load() || g_app->playback_reset.load(); });
                }
                else
                {
                    while (!g_app->stop && g_app->playing && !g_app->playback_reset.load())
                    {
                        LARGE_INTEGER spin_now {};
                        QueryPerformanceCounter(&spin_now);
                        if (spin_now.QuadPart >= next_tick.QuadPart)
                            break;
                        YieldProcessor();
                    }
                }
                continue;
            }

            if (!g_app->playing)
                continue;

            const int next_frame = (local_frame + 1) % std::max(total, 1);
            if (GetResidentSlot(next_frame) >= 0)
            {
                local_frame = next_frame;
                g_app->current_frame = next_frame;
                if (RenderFrame(next_frame))
                {
                    next_tick.QuadPart += frame_ticks;
                }
                else
                {
                    next_tick.QuadPart = now.QuadPart + std::max<LONGLONG>(1, frame_ticks / 4);
                }
            }
            else
            {
                next_tick.QuadPart = now.QuadPart + std::max<LONGLONG>(1, frame_ticks / 4);
            }

            if (next_tick.QuadPart < now.QuadPart)
                next_tick.QuadPart = now.QuadPart + frame_ticks;
        }
    });
}

void SeekTo(int frame)
{
    if (!g_app || g_app->probe.files.empty()) return;
    const int total = static_cast<int>(g_app->probe.files.size());
    frame = std::clamp(frame, 0, total - 1);
    g_app->current_frame = frame;
    g_app->playback_reset = true;
    UploadFrame(frame);
    RenderFrame(frame);
    g_app->cv.notify_all();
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
            g_app->playing = !g_app->playing.load();
            g_app->playback_reset = true;
            g_app->cv.notify_all();
            return 0;
        case VK_LEFT:
            g_app->playing = false;
            SeekTo(g_app->current_frame.load() - 1);
            return 0;
        case VK_RIGHT:
            g_app->playing = false;
            SeekTo(g_app->current_frame.load() + 1);
            return 0;
        case VK_HOME:
            g_app->playing = false;
            SeekTo(0);
            return 0;
        case VK_END:
            g_app->playing = false;
            SeekTo(static_cast<int>(g_app->probe.files.size()) - 1);
            return 0;
        case '1':
            g_app->fps = 24;
            g_app->playback_reset = true;
            g_app->cv.notify_all();
            return 0;
        case '2':
            g_app->fps = 30;
            g_app->playback_reset = true;
            g_app->cv.notify_all();
            return 0;
        case '3':
            g_app->fps = 60;
            g_app->playback_reset = true;
            g_app->cv.notify_all();
            return 0;
        case VK_ESCAPE:
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;

    case WM_TIMER:
        if (wParam == TIMER_TITLE)
            SetWindowTextW(hwnd, BuildTitle().c_str());
        return 0;

    case WM_APP + 1:
    {
        std::unique_ptr<std::wstring> error(reinterpret_cast<std::wstring*>(lParam));
        MessageBoxW(hwnd, error ? error->c_str() : L"Preload failed", L"Minimal EXR Player", MB_ICONERROR);
        DestroyWindow(hwnd);
        return 0;
    }

    case WM_APP + 2:
        RenderFrame(g_app->current_frame.load());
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
            g_app->cv.notify_all();
            KillTimer(hwnd, TIMER_TITLE);
            if (g_app->preload_thread.joinable())
                g_app->preload_thread.join();
            if (g_app->upload_thread.joinable())
                g_app->upload_thread.join();
            if (g_app->playback_thread.joinable())
                g_app->playback_thread.join();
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
    wc.lpszClassName = L"ExrMinimalViewportWindow";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowW(
        wc.lpszClassName,
        L"Minimal EXR Player",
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
        MessageBoxW(hwnd, error.c_str(), L"Minimal EXR Player", MB_ICONERROR);
        DestroyWindow(hwnd);
        timeEndPeriod(1);
        return 2;
    }

    PlaybackCoreOptions core_options {};
    core_options.workers = 0;
    core_options.prefer_cuda = true;
    core_options.exposure = 0.0f;
    core_options.startup_runway = 12;
    if (!g_app->core.Open(folder, core_options, error))
    {
        MessageBoxW(hwnd, error.c_str(), L"Minimal EXR Player", MB_ICONERROR);
        DestroyWindow(hwnd);
        timeEndPeriod(1);
        return 3;
    }

    g_app->probe = g_app->core.Probe();
    const int desired_slots = std::clamp((g_app->fps.load() + 12) * 2, 80, 144);
    g_app->renderer->ConfigureFrameCapacity(
        g_app->probe.first_frame.width,
        g_app->probe.first_frame.height,
        g_app->probe.files.size(),
        static_cast<size_t>(desired_slots));
    const int capacity = static_cast<int>(g_app->renderer->FrameCapacity());
    const int playback_working_set = std::min(capacity, std::max(96, g_app->fps.load() + 36));
    g_app->gpu_slot_budget = capacity;
    g_app->gpu_window_ahead = std::max(g_app->fps.load() + 6, (playback_working_set * 2) / 3);
    g_app->gpu_window_behind = std::max(8, playback_working_set / 10);
    g_app->seam_window = std::max(10, playback_working_set / 10);
    g_app->decode_window_ahead = std::max(g_app->fps.load() * 2, playback_working_set);
    g_app->decode_window_behind = std::max(8, g_app->fps.load() / 4);
    g_app->decode_backfill_batch = std::max(24, g_app->fps.load());
    g_app->slot_to_frame.assign(static_cast<size_t>(capacity), -1);

    ShowWindow(hwnd, show_cmd);
    UpdateWindow(hwnd);

    PrimeInitialFrame(0, std::chrono::milliseconds(1500));
    g_app->current_frame = 0;
    g_app->displayed_frame = 0;

    StartPlaybackThread();
    StartPreloadThread();
    StartUploadThread();
    SetTimer(hwnd, TIMER_TITLE, 250, nullptr);

    MSG msg {};
    while (GetMessageW(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    timeEndPeriod(1);
    return 0;
}
