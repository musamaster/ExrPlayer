#include "cuda_tonemap.h"
#include "d3d11_renderer.h"
#include "playback_core.h"
#include "sequence_probe.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shobjidl.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <cstdio>
#include <string>
#include <thread>
#include <optional>
#include <vector>

namespace
{
constexpr int IDC_OPEN = 1001;
constexpr int IDC_PLAY = 1002;
constexpr int IDC_STOP = 1003;
constexpr int IDC_TIMELINE = 1004;
constexpr int IDC_FPS24 = 1005;
constexpr int IDC_FPS30 = 1006;
constexpr int IDC_FPS60 = 1007;
constexpr int IDC_STATUS = 1008;
constexpr int IDC_PREV = 1009;
constexpr int IDC_NEXT = 1010;
constexpr int IDC_FRAME = 1011;
constexpr int IDC_FPS_COUNTER = 1012;
constexpr int TIMER_PLAYBACK = 1;
constexpr int TIMER_PREFETCH = 2;
constexpr int TIMER_UI_SYNC = 3;
constexpr int TOP_BAR_HEIGHT = 40;
constexpr int BOTTOM_BAR_HEIGHT = 64;
constexpr wchar_t kTimelineClassName[] = L"ExrTimelineControl";
constexpr wchar_t kViewportClassName[] = L"ExrViewportControl";

struct FrameSlot
{
    bool ready = false;
    bool loading = false;
    DecodedFrame frame;
};

struct AppState
{
    HWND hwnd = nullptr;
    HWND viewport = nullptr;
    HWND timeline = nullptr;
    HWND status_label = nullptr;
    HWND frame_label = nullptr;
    HWND fps_label = nullptr;
    HFONT ui_font = nullptr;
    HFONT icon_font = nullptr;
    std::unique_ptr<D3D11Renderer> renderer;
    std::unique_ptr<PlaybackCore> core;
    std::vector<std::filesystem::path> files;
    SequenceProbeResult probe;
    std::mutex mutex;
    std::condition_variable playback_wake_cv;
    std::thread playback_thread;
    std::atomic<bool> stop { false };
    std::atomic<bool> stop_playback_thread { false };
    std::atomic<bool> playback_paused { true };
    std::atomic<bool> decode_notify_pending { false };
    bool playing = false;
    int fps = 24;
    int current = 0;
    int last_presented = -1;
    std::atomic<int> playback_index { 0 };
    std::atomic<int> viewport_frame { 0 };
    std::atomic<int> playback_start_frame { 0 };
    std::atomic<LONGLONG> playback_start_tick { 0 };
    std::atomic<unsigned long long> playback_generation { 0 };
    float exposure = 0.0f;
    bool prefer_cuda = true;
    bool use_cuda_direct_upload = false;
    bool full_sequence_fits_gpu = false;
    std::vector<uint8_t> gpu_uploaded;
    int gpu_uploaded_count = 0;
    int prefetch_ahead = 96;
    int max_cached_distance = 320;
    int max_cpu_cached_frames = 512;
    int worker_count = 4;
    int upload_budget_per_tick = 6;
    LARGE_INTEGER qpc_frequency {};
    LARGE_INTEGER last_tick {};
    LARGE_INTEGER fps_sample_start {};
    double playback_accumulator_ms = 0.0;
    ULONGLONG last_status_update_ms = 0;
    ULONGLONG last_timeline_update_ms = 0;
    ULONGLONG last_playback_ui_update_ms = 0;
    int presented_frames = 0;
    double measured_fps = 0.0;
    std::atomic<LONGLONG> play_request_tick { 0 };
    std::atomic<LONGLONG> seek_request_tick { 0 };
    std::atomic<bool> pending_play_latency { false };
    std::atomic<bool> pending_seek_latency { false };
    double last_play_latency_ms = 0.0;
    double last_seek_latency_ms = 0.0;
    int slow_present_frames = 0;
    std::wstring status = L"Open a folder";
};

std::unique_ptr<AppState> g_app;

int TimelineFrameFromPoint(int x, const RECT& rc)
{
    if (!g_app || g_app->files.empty()) return 0;
    const int total = static_cast<int>(g_app->files.size());
    const int left = rc.left + 8;
    const int right = rc.right - 8;
    const int width = std::max(1, static_cast<int>(right - left));
    const float t = std::clamp(static_cast<float>(x - left) / static_cast<float>(width), 0.0f, 1.0f);
    return std::clamp(static_cast<int>(t * static_cast<float>(std::max(total - 1, 0)) + 0.5f), 0, total - 1);
}

int WrapFrameIndex(int index, int total)
{
    if (total <= 0) return 0;
    const int wrapped = index % total;
    return wrapped < 0 ? wrapped + total : wrapped;
}

int CircularFrameDistance(int a, int b, int total)
{
    if (total <= 0) return 0;
    const int direct = std::abs(a - b);
    return std::min(direct, total - direct);
}

bool IsFrameBuffered(size_t index)
{
    if (!g_app) return false;
    if (index < g_app->gpu_uploaded.size() && g_app->gpu_uploaded[index]) return true;
    return g_app->core && g_app->core->IsReady(static_cast<int>(index));
}

void DrawTimeline(HDC hdc, RECT rc)
{
    HBRUSH bg = CreateSolidBrush(RGB(24, 26, 30));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    RECT track = rc;
    track.left += 8;
    track.right -= 8;
    track.top += 18;
    track.bottom = track.top + 10;

    HBRUSH track_bg = CreateSolidBrush(RGB(52, 56, 62));
    FillRect(hdc, &track, track_bg);
    DeleteObject(track_bg);

    if (!g_app || g_app->files.empty())
        return;

    const int total = static_cast<int>(g_app->files.size());
    const int width = std::max(1, static_cast<int>(track.right - track.left));

    HBRUSH buffered_brush = CreateSolidBrush(RGB(84, 169, 255));
    for (int i = 0; i < total; ++i)
    {
        if (!IsFrameBuffered(static_cast<size_t>(i))) continue;
        const int x0 = track.left + (i * width) / std::max(total - 1, 1);
        RECT r { x0, track.top, std::min(x0 + 2, static_cast<int>(track.right)), track.bottom };
        FillRect(hdc, &r, buffered_brush);
    }
    DeleteObject(buffered_brush);

    const int tick_step = (total > 1000) ? 100 : ((total > 200) ? 50 : 10);
    HPEN tick_pen = CreatePen(PS_SOLID, 1, RGB(145, 148, 155));
    HPEN old_pen = static_cast<HPEN>(SelectObject(hdc, tick_pen));
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(170, 174, 180));
    for (int frame = 0; frame < total; frame += tick_step)
    {
        const int x = track.left + (frame * width) / std::max(total - 1, 1);
        MoveToEx(hdc, x, track.top - 7, nullptr);
        LineTo(hdc, x, track.bottom + 8);
        std::wstring label = std::to_wstring(frame);
        TextOutW(hdc, x - 10, track.bottom + 10, label.c_str(), static_cast<int>(label.size()));
    }
    if ((total - 1) % tick_step != 0)
    {
        const int frame = total - 1;
        const int x = track.left + (frame * width) / std::max(total - 1, 1);
        MoveToEx(hdc, x, track.top - 7, nullptr);
        LineTo(hdc, x, track.bottom + 8);
        std::wstring label = std::to_wstring(frame);
        TextOutW(hdc, x - 16, track.bottom + 10, label.c_str(), static_cast<int>(label.size()));
    }

    const int playhead_x = track.left + (g_app->current * width) / std::max(total - 1, 1);
    HPEN play_pen = CreatePen(PS_SOLID, 2, RGB(255, 208, 90));
    SelectObject(hdc, play_pen);
    MoveToEx(hdc, playhead_x, track.top - 10, nullptr);
    LineTo(hdc, playhead_x, track.bottom + 18);
    SelectObject(hdc, old_pen);
    DeleteObject(play_pen);
    DeleteObject(tick_pen);
}

void PaintTimelineBuffered(HWND hwnd)
{
    PAINTSTRUCT ps {};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc {};
    GetClientRect(hwnd, &rc);
    const int buffer_width = std::max<int>(1, static_cast<int>(rc.right - rc.left));
    const int buffer_height = std::max<int>(1, static_cast<int>(rc.bottom - rc.top));

    HDC mem_dc = CreateCompatibleDC(hdc);
    HBITMAP bitmap = CreateCompatibleBitmap(hdc, buffer_width, buffer_height);
    HGDIOBJ old_bitmap = SelectObject(mem_dc, bitmap);

    DrawTimeline(mem_dc, rc);
    BitBlt(hdc, 0, 0, buffer_width, buffer_height, mem_dc, 0, 0, SRCCOPY);

    SelectObject(mem_dc, old_bitmap);
    DeleteObject(bitmap);
    DeleteDC(mem_dc);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK TimelineProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_LBUTTONDOWN:
    case WM_MOUSEMOVE:
        if (msg == WM_MOUSEMOVE && (wParam & MK_LBUTTON) == 0)
            return 0;
        if (msg == WM_LBUTTONDOWN)
            SetCapture(hwnd);
        {
            RECT rc {};
            GetClientRect(hwnd, &rc);
            const int x = GET_X_LPARAM(lParam);
            const int frame = TimelineFrameFromPoint(x, rc);
            PostMessageW(GetParent(hwnd), WM_HSCROLL, 0, reinterpret_cast<LPARAM>(hwnd));
            InvalidateRect(hwnd, nullptr, FALSE);
            SendMessageW(GetParent(hwnd), WM_APP + 3, static_cast<WPARAM>(frame), 0);
        }
        return 0;

    case WM_LBUTTONUP:
        ReleaseCapture();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        PaintTimelineBuffered(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ResizeControls(HWND hwnd, int width, int height)
{
    if (!g_app) return;

    const int viewport_top = TOP_BAR_HEIGHT;
    const int viewport_height = std::max(1, height - TOP_BAR_HEIGHT - BOTTOM_BAR_HEIGHT);
    HDWP dwp = BeginDeferWindowPos(10);
    if (g_app->viewport)
        dwp = DeferWindowPos(dwp, g_app->viewport, HWND_BOTTOM, 0, viewport_top, width, viewport_height, SWP_SHOWWINDOW);

    const int bottom_y = height - BOTTOM_BAR_HEIGHT + 12;
    const int transport_w = 34;
    const int fps_w = 40;
    const int gap = 8;
    int x = 16;

    HWND play = GetDlgItem(hwnd, IDC_PLAY);
    HWND stop = GetDlgItem(hwnd, IDC_STOP);
    HWND prev = GetDlgItem(hwnd, IDC_PREV);
    HWND next = GetDlgItem(hwnd, IDC_NEXT);
    HWND fps24 = GetDlgItem(hwnd, IDC_FPS24);
    HWND fps30 = GetDlgItem(hwnd, IDC_FPS30);
    HWND fps60 = GetDlgItem(hwnd, IDC_FPS60);
    if (play) dwp = DeferWindowPos(dwp, play, nullptr, x, bottom_y, transport_w, 34, SWP_NOZORDER);
    x += transport_w + gap;
    if (prev) dwp = DeferWindowPos(dwp, prev, nullptr, x, bottom_y, transport_w, 34, SWP_NOZORDER);
    x += transport_w + gap;
    if (stop) dwp = DeferWindowPos(dwp, stop, nullptr, x, bottom_y, transport_w, 34, SWP_NOZORDER);
    x += transport_w + gap;
    if (next) dwp = DeferWindowPos(dwp, next, nullptr, x, bottom_y, transport_w, 34, SWP_NOZORDER);
    x += transport_w + 14;
    if (fps24) dwp = DeferWindowPos(dwp, fps24, nullptr, x, bottom_y, fps_w, 34, SWP_NOZORDER);
    x += fps_w + 6;
    if (fps30) dwp = DeferWindowPos(dwp, fps30, nullptr, x, bottom_y, fps_w, 34, SWP_NOZORDER);
    x += fps_w + 6;
    if (fps60) dwp = DeferWindowPos(dwp, fps60, nullptr, x, bottom_y, fps_w, 34, SWP_NOZORDER);
    x += fps_w + 16;

    const int fps_label_width = 120;
    const int fps_label_x = std::max(200, width - fps_label_width - 16);
    const int status_x = 150;
    if (g_app->status_label)
        dwp = DeferWindowPos(dwp, g_app->status_label, nullptr, status_x, 10, std::max(180, fps_label_x - status_x - 12), 20, SWP_NOZORDER);
    if (g_app->fps_label)
        dwp = DeferWindowPos(dwp, g_app->fps_label, nullptr, fps_label_x, 10, fps_label_width, 20, SWP_NOZORDER);
    if (g_app->timeline)
        dwp = DeferWindowPos(dwp, g_app->timeline, nullptr, x, bottom_y + 2, std::max(120, width - x - 16), 30, SWP_NOZORDER);
    if (g_app->frame_label)
        dwp = DeferWindowPos(dwp, g_app->frame_label, nullptr, width / 2 - 50, bottom_y - 2, 100, 20, SWP_NOZORDER);
    EndDeferWindowPos(dwp);
    if (g_app->timeline)
        InvalidateRect(g_app->timeline, nullptr, FALSE);
    if (g_app->viewport)
        InvalidateRect(g_app->viewport, nullptr, FALSE);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

void UpdateTimelineRange()
{
    if (g_app->timeline)
        InvalidateRect(g_app->timeline, nullptr, FALSE);
    if (g_app->frame_label)
    {
        const std::wstring label = g_app->files.empty() ? L"--" : std::to_wstring(g_app->current);
        SetWindowTextW(g_app->frame_label, label.c_str());
    }
}

void SetStatus(const std::wstring& text)
{
    g_app->status = text;
    if (g_app->status_label)
        SetWindowTextW(g_app->status_label, g_app->status.c_str());
}

bool HasFullGpuResidency()
{
    return g_app &&
        g_app->full_sequence_fits_gpu &&
        !g_app->files.empty() &&
        g_app->gpu_uploaded_count >= static_cast<int>(g_app->files.size());
}

std::wstring BuildStatusText(int idx = -1)
{
    if (!g_app) return L"";

    const int total = static_cast<int>(g_app->files.size());
    std::wstring text = total > 0
        ? (L"Loaded " + std::to_wstring(g_app->core ? g_app->core->DecodedCount() : 0) + L"/" + std::to_wstring(total) +
           L"  GPU " + std::to_wstring(g_app->gpu_uploaded_count) + L"/" + std::to_wstring(total))
        : L"Open a folder";

    if (!g_app->probe.first_frame.compression.empty())
        text += L"  " + g_app->probe.first_frame.compression;
    text += g_app->probe.is_dwab ? L"  GPU present on" : L"  CPU decode fallback";

    if (idx >= 0)
    {
        DecodedFrame frame;
        if (g_app->core && g_app->core->TryGetDecodedFrame(idx, frame))
        {
            text += L"  " + frame.decoder_name;
            text += L"  Decode " + std::to_wstring(static_cast<int>(frame.decode_ms)) + L" ms";
        }
    }

    if (g_app->renderer)
    {
        text += L"  VRAM cache " + std::to_wstring(g_app->renderer->FrameCapacity()) + L" frames";
        const auto render_stats = g_app->renderer->GetRenderStats();
        if (render_stats.render_count > 0)
        {
            text += L"  Present " + std::to_wstring(static_cast<int>(render_stats.last_render_ms + 0.5)) +
                L"/" + std::to_wstring(static_cast<int>(render_stats.avg_render_ms + 0.5)) +
                L"/" + std::to_wstring(static_cast<int>(render_stats.max_render_ms + 0.5)) + L" ms";
        }
    }

    if (g_app->last_play_latency_ms > 0.0)
        text += L"  PlayStart " + std::to_wstring(static_cast<int>(g_app->last_play_latency_ms + 0.5)) + L" ms";
    if (g_app->last_seek_latency_ms > 0.0)
        text += L"  Seek " + std::to_wstring(static_cast<int>(g_app->last_seek_latency_ms + 0.5)) + L" ms";
    if (g_app->slow_present_frames > 0)
        text += L"  SlowFrames " + std::to_wstring(g_app->slow_present_frames);

    if (HasFullGpuResidency())
        text += L"  Full GPU resident";
    else if (g_app->full_sequence_fits_gpu)
        text += L"  Full GPU resident target";

    return text;
}

void UpdateFpsLabel(bool reset = false)
{
    if (!g_app || !g_app->fps_label) return;
    if (reset)
    {
        g_app->presented_frames = 0;
        g_app->measured_fps = 0.0;
        QueryPerformanceCounter(&g_app->fps_sample_start);
    }

    std::wstring text = L"FPS " + std::to_wstring(static_cast<int>(g_app->measured_fps + 0.5)) +
        L" / " + std::to_wstring(g_app->fps);
    SetWindowTextW(g_app->fps_label, text.c_str());
}

void NotePresentedFrame(int frame, const LARGE_INTEGER& now)
{
    if (!g_app) return;
    if (g_app->renderer)
    {
        const auto render_stats = g_app->renderer->GetRenderStats();
        if (render_stats.last_render_ms > 20.0)
            ++g_app->slow_present_frames;
    }

    if (g_app->pending_play_latency.exchange(false))
    {
        const LONGLONG started = g_app->play_request_tick.load();
        if (started > 0)
        {
            g_app->last_play_latency_ms =
                (static_cast<double>(now.QuadPart - started) * 1000.0) /
                static_cast<double>(std::max<LONGLONG>(1, g_app->qpc_frequency.QuadPart));
        }
    }

    if (g_app->pending_seek_latency.exchange(false))
    {
        const LONGLONG started = g_app->seek_request_tick.load();
        if (started > 0)
        {
            g_app->last_seek_latency_ms =
                (static_cast<double>(now.QuadPart - started) * 1000.0) /
                static_cast<double>(std::max<LONGLONG>(1, g_app->qpc_frequency.QuadPart));
        }
    }

    const ULONGLONG now_ms = GetTickCount64();
    if (now_ms - g_app->last_status_update_ms >= 250)
    {
        g_app->last_status_update_ms = now_ms;
        PostMessageW(g_app->hwnd, WM_APP + 4, static_cast<WPARAM>(frame), 0);
    }
}

int PrefetchCenterFrame()
{
    if (!g_app) return 0;
    return g_app->playing ? g_app->playback_index.load() : g_app->current;
}

int ViewportFrame()
{
    if (!g_app) return 0;
    return g_app->playing ? g_app->viewport_frame.load() : g_app->current;
}

int CountGpuRunwayAhead(int start, int max_frames);
void PrimePlaybackRunway(int center, int min_runway);
void RequestFrameWindow(int center);
bool UploadFrameToRenderer(size_t index);
void PumpNearbyUploads(int center, int budget);
void UpdatePrefetchTimer();

void RenderCurrentFrame()
{
    if (!g_app || !g_app->renderer || g_app->current < 0) return;
    g_app->renderer->Render(static_cast<size_t>(g_app->current));
    ++g_app->presented_frames;

    LARGE_INTEGER now {};
    QueryPerformanceCounter(&now);
    const double elapsed_ms =
        (static_cast<double>(now.QuadPart - g_app->fps_sample_start.QuadPart) * 1000.0) /
        static_cast<double>(std::max<LONGLONG>(1, g_app->qpc_frequency.QuadPart));
    if (elapsed_ms >= 250.0)
    {
        g_app->measured_fps = (static_cast<double>(g_app->presented_frames) * 1000.0) / elapsed_ms;
        g_app->presented_frames = 0;
        g_app->fps_sample_start = now;
        UpdateFpsLabel();
    }
    NotePresentedFrame(g_app->current, now);
}

void SyncUiToViewport()
{
    if (!g_app || !g_app->playing) return;
    const int frame = g_app->viewport_frame.load();
    g_app->current = frame;
    g_app->last_presented = frame;

    if (g_app->frame_label)
    {
        const std::wstring label = std::to_wstring(frame);
        SetWindowTextW(g_app->frame_label, label.c_str());
    }
    UpdateFpsLabel();
    if (g_app->timeline && !HasFullGpuResidency())
        InvalidateRect(g_app->timeline, nullptr, FALSE);
}

void UpdatePlaybackTimer()
{
    if (!g_app->playing)
    {
        KillTimer(g_app->hwnd, TIMER_PLAYBACK);
        return;
    }

    QueryPerformanceCounter(&g_app->last_tick);
    g_app->playback_accumulator_ms = 0.0;
    UpdateFpsLabel(true);
    SetTimer(g_app->hwnd, TIMER_PLAYBACK, 1, nullptr);
}

void PausePlayback()
{
    if (!g_app) return;
    g_app->playing = false;
    g_app->playback_paused = true;
    KillTimer(g_app->hwnd, TIMER_PREFETCH);
    KillTimer(g_app->hwnd, TIMER_UI_SYNC);
    g_app->current = g_app->viewport_frame.load();
    g_app->last_presented = g_app->current;
    if (g_app->frame_label)
    {
        const std::wstring label = std::to_wstring(g_app->current);
        SetWindowTextW(g_app->frame_label, label.c_str());
    }
    if (g_app->timeline)
        InvalidateRect(g_app->timeline, nullptr, FALSE);
    g_app->playback_wake_cv.notify_all();
    UpdatePrefetchTimer();
}

void ShutdownPlaybackThread()
{
    if (!g_app) return;
    g_app->playing = false;
    g_app->playback_paused = true;
    g_app->stop_playback_thread = true;
    KillTimer(g_app->hwnd, TIMER_PREFETCH);
    KillTimer(g_app->hwnd, TIMER_UI_SYNC);
    g_app->playback_wake_cv.notify_all();
    if (g_app->playback_thread.joinable())
        g_app->playback_thread.join();
}

void StartPlaybackThread()
{
    if (!g_app || g_app->files.empty()) return;
    g_app->playing = true;
    g_app->playback_paused = false;
    g_app->playback_index = g_app->current;
    g_app->viewport_frame = g_app->current;
    const bool full_gpu_resident = HasFullGpuResidency();
    LARGE_INTEGER start_tick {};
    QueryPerformanceCounter(&start_tick);
    g_app->play_request_tick = start_tick.QuadPart;
    g_app->pending_play_latency = true;
    g_app->slow_present_frames = 0;
    g_app->playback_start_frame = g_app->current;
    g_app->playback_start_tick = start_tick.QuadPart;
    g_app->playback_generation.fetch_add(1);
    if (!full_gpu_resident)
    {
        RequestFrameWindow(g_app->current);
        PumpNearbyUploads(g_app->current, std::max(48, g_app->upload_budget_per_tick * 6));
    }
    g_app->last_tick = start_tick;
    UpdateFpsLabel(true);
    if (full_gpu_resident)
    {
        KillTimer(g_app->hwnd, TIMER_PREFETCH);
        KillTimer(g_app->hwnd, TIMER_UI_SYNC);
    }
    else
    {
        UpdatePrefetchTimer();
    }
    if (g_app->renderer.get() != nullptr && (g_app->renderer->HasFrame(static_cast<size_t>(g_app->current)) ||
        UploadFrameToRenderer(static_cast<size_t>(g_app->current))))
        g_app->renderer->Render(static_cast<size_t>(g_app->current));

    if (g_app->playback_thread.joinable())
    {
        g_app->playback_wake_cv.notify_all();
        return;
    }

    g_app->stop_playback_thread = false;
    g_app->playback_thread = std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        LARGE_INTEGER freq {};
        QueryPerformanceFrequency(&freq);
        unsigned long long local_generation = g_app->playback_generation.load();
        int sequential_frame = g_app->viewport_frame.load();
        LARGE_INTEGER sequential_next_tick {};
        QueryPerformanceCounter(&sequential_next_tick);

        while (!g_app->stop_playback_thread)
        {
            {
                std::unique_lock lock(g_app->mutex);
                g_app->playback_wake_cv.wait(lock, [] {
                    return g_app->stop_playback_thread.load() || !g_app->playback_paused.load();
                });
            }
            if (g_app->stop_playback_thread)
                return;

            const int total = static_cast<int>(g_app->files.size());
            if (total <= 0)
            {
                g_app->playback_paused = true;
                continue;
            }

            while (!g_app->stop_playback_thread && !g_app->playback_paused)
            {
                const bool full_gpu_resident = HasFullGpuResidency();
                const double frame_ms = 1000.0 / static_cast<double>(std::max(g_app->fps, 1));
                const LONGLONG frame_ticks = std::max<LONGLONG>(
                    1,
                    static_cast<LONGLONG>((frame_ms / 1000.0) * static_cast<double>(freq.QuadPart)));
                LARGE_INTEGER now {};
                QueryPerformanceCounter(&now);

                const unsigned long long generation = g_app->playback_generation.load();
                if (generation != local_generation)
                {
                    local_generation = generation;
                    sequential_frame = g_app->viewport_frame.load();
                    sequential_next_tick = now;
                }

                int target_index = sequential_frame;
                if (full_gpu_resident)
                {
                    if (now.QuadPart < sequential_next_tick.QuadPart)
                    {
                        const LONGLONG remaining_ticks = sequential_next_tick.QuadPart - now.QuadPart;
                        const double remaining_ms = (static_cast<double>(remaining_ticks) * 1000.0) / static_cast<double>(freq.QuadPart);
                        if (remaining_ms > 0.5)
                        {
                            std::unique_lock lock(g_app->mutex);
                            g_app->playback_wake_cv.wait_for(
                                lock,
                                std::chrono::milliseconds(std::max(1, static_cast<int>(remaining_ms) - 1)),
                                [] { return g_app->stop_playback_thread.load() || g_app->playback_paused.load(); });
                        }
                        else
                        {
                            while (!g_app->stop_playback_thread && !g_app->playback_paused)
                            {
                                LARGE_INTEGER spin_now {};
                                QueryPerformanceCounter(&spin_now);
                                if (spin_now.QuadPart >= sequential_next_tick.QuadPart)
                                    break;
                                YieldProcessor();
                            }
                        }
                        continue;
                    }

                    target_index = WrapFrameIndex(sequential_frame + 1, total);
                }
                else
                {
                    const int start_frame = g_app->playback_start_frame.load();
                    const LONGLONG start_tick_qpc = g_app->playback_start_tick.load();
                    const LONGLONG elapsed_ticks = std::max<LONGLONG>(0, now.QuadPart - start_tick_qpc);
                    const LONGLONG elapsed_frames = elapsed_ticks / frame_ticks;
                    target_index = WrapFrameIndex(start_frame + static_cast<int>(elapsed_frames), total);

                    if (CountGpuRunwayAhead(target_index, 8) < 8)
                        RequestFrameWindow(target_index);
                }

                if (g_app->renderer.get() != nullptr &&
                    (full_gpu_resident || g_app->renderer->HasFrame(static_cast<size_t>(target_index))))
                {
                    const int displayed = g_app->viewport_frame.load();
                    if (target_index != displayed)
                    {
                        g_app->playback_index = target_index;
                        g_app->viewport_frame = target_index;
                        g_app->renderer->Render(static_cast<size_t>(target_index));
                        ++g_app->presented_frames;

                        const double elapsed_ms =
                            (static_cast<double>(now.QuadPart - g_app->fps_sample_start.QuadPart) * 1000.0) /
                            static_cast<double>(std::max<LONGLONG>(1, g_app->qpc_frequency.QuadPart));
                        if (elapsed_ms >= 250.0)
                        {
                            g_app->measured_fps = (static_cast<double>(g_app->presented_frames) * 1000.0) / elapsed_ms;
                            g_app->presented_frames = 0;
                            g_app->fps_sample_start = now;
                        }
                        NotePresentedFrame(target_index, now);
                        if (full_gpu_resident)
                        {
                            sequential_frame = target_index;
                            sequential_next_tick.QuadPart = now.QuadPart + frame_ticks;
                        }
                    }
                    else if (full_gpu_resident)
                    {
                        sequential_next_tick.QuadPart = now.QuadPart + frame_ticks;
                    }
                }

                const LONGLONG next_frame_tick = full_gpu_resident
                    ? sequential_next_tick.QuadPart
                    : (g_app->playback_start_tick.load() + (((std::max<LONGLONG>(0, now.QuadPart - g_app->playback_start_tick.load()) / frame_ticks) + 1) * frame_ticks));
                const LONGLONG remaining_ticks = next_frame_tick - now.QuadPart;
                if (remaining_ticks > 0)
                {
                    const double remaining_ms = (static_cast<double>(remaining_ticks) * 1000.0) / static_cast<double>(freq.QuadPart);
                    if (remaining_ms > 0.5)
                    {
                        std::unique_lock lock(g_app->mutex);
                        g_app->playback_wake_cv.wait_for(
                            lock,
                            std::chrono::milliseconds(std::max(1, static_cast<int>(remaining_ms) - 1)),
                            [] { return g_app->stop_playback_thread.load() || g_app->playback_paused.load(); });
                    }
                    else
                    {
                        while (!g_app->stop_playback_thread && !g_app->playback_paused)
                        {
                            LARGE_INTEGER spin_now {};
                            QueryPerformanceCounter(&spin_now);
                            if (spin_now.QuadPart >= next_frame_tick)
                                break;
                            YieldProcessor();
                        }
                    }
                }
            }
        }
    });

    g_app->playback_wake_cv.notify_all();
}

void UpdatePrefetchTimer()
{
    if (!g_app || g_app->files.empty())
    {
        KillTimer(g_app->hwnd, TIMER_PREFETCH);
        KillTimer(g_app->hwnd, TIMER_UI_SYNC);
        return;
    }

    if (HasFullGpuResidency())
    {
        KillTimer(g_app->hwnd, TIMER_PREFETCH);
        if (g_app->playing)
        {
            KillTimer(g_app->hwnd, TIMER_UI_SYNC);
            return;
        }
    }
    else
        SetTimer(g_app->hwnd, TIMER_PREFETCH, g_app->playing ? 16 : 8, nullptr);
    const UINT ui_sync_ms = g_app->playing
        ? (HasFullGpuResidency() ? 250u : 100u)
        : 33u;
    SetTimer(g_app->hwnd, TIMER_UI_SYNC, ui_sync_ms, nullptr);
}

void StopLoader()
{
    if (g_app && g_app->core)
        g_app->core->Close();
}

void TrimFrameCacheLocked()
{
    // CPU cache ownership moved into PlaybackCore.
}

void RequestFrameWindow(int center)
{
    if (!g_app || !g_app->core || g_app->files.empty()) return;
    g_app->core->RequestForwardWindow(std::max(0, center), g_app->prefetch_ahead);
}

bool UploadFrameToRenderer(size_t index)
{
    if (!g_app->renderer || !g_app->renderer->HasFrame(index))
    {
        if (!g_app->core) return false;
        bool uploaded = false;
        std::wstring error;
        if (!g_app->core->WithDecodedFrame(static_cast<int>(index), [&](const DecodedFrame& frame) {
                uploaded = g_app->renderer->UploadFrame(index, frame, error);
                return uploaded;
            }))
            return false;
        if (!uploaded)
        {
            if (!error.empty())
                SetStatus(L"GPU upload failed: " + error);
            return false;
        }

        if (index < g_app->gpu_uploaded.size() && !g_app->gpu_uploaded[index])
        {
            g_app->gpu_uploaded[index] = 1;
            ++g_app->gpu_uploaded_count;
        }
        g_app->core->MarkUploaded(static_cast<int>(index));
    }
    return true;
}

int CountGpuCachedFrames()
{
    if (!g_app || !g_app->renderer) return 0;
    int cached = 0;
    for (size_t i = 0; i < g_app->files.size(); ++i)
    {
        if (g_app->renderer->HasFrame(i))
            ++cached;
    }
    return cached;
}

void UploadMissingGpuFrames(int center, int budget)
{
    if (!g_app || !g_app->renderer || g_app->files.empty() || budget <= 0) return;
    const int total = static_cast<int>(g_app->files.size());
    int uploaded = 0;

    for (int offset = 0; offset < total && uploaded < budget; ++offset)
    {
        const int idx = WrapFrameIndex(center + offset, total);
        if (g_app->renderer->HasFrame(static_cast<size_t>(idx)))
            continue;
        if (UploadFrameToRenderer(static_cast<size_t>(idx)))
            ++uploaded;
    }
}

void PumpNearbyUploads(int center, int budget)
{
    if (!g_app || !g_app->renderer || g_app->files.empty() || budget <= 0) return;

    const int total = static_cast<int>(g_app->files.size());
    const int behind = g_app->prefetch_ahead / 3;
    const bool allow_wrap = (center + g_app->prefetch_ahead >= total);
    const int begin = allow_wrap ? -behind : std::max(-behind, -center);
    const int end = allow_wrap ? g_app->prefetch_ahead : std::min(g_app->prefetch_ahead, total - 1 - center);
    int uploaded = 0;

    auto try_upload = [&](int idx) -> bool
    {
        if (!allow_wrap && (idx < 0 || idx >= total))
            return false;
        const int resolved = allow_wrap ? WrapFrameIndex(idx, total) : idx;
        return UploadFrameToRenderer(static_cast<size_t>(resolved));
    };

    if (try_upload(center))
        ++uploaded;

    for (int radius = 1; uploaded < budget && radius <= std::max(-begin, end); ++radius)
    {
        if (uploaded < budget && radius <= end && try_upload(center + radius))
            ++uploaded;
        if (uploaded < budget && radius <= -begin && try_upload(center - radius))
            ++uploaded;
    }
}

int CountGpuRunwayAhead(int start, int max_frames)
{
    if (!g_app || !g_app->renderer || g_app->files.empty()) return 0;
    const int total = static_cast<int>(g_app->files.size());
    int ready = 0;
    for (int offset = 0; offset < max_frames; ++offset)
    {
        const int idx = WrapFrameIndex(start + offset, total);
        if (!g_app->renderer->HasFrame(static_cast<size_t>(idx)))
            break;
        ++ready;
    }
    return ready;
}

void PrimePlaybackRunway(int center, int min_runway)
{
    if (!g_app || g_app->files.empty()) return;
    RequestFrameWindow(center);
    PumpNearbyUploads(center, std::min(g_app->upload_budget_per_tick, std::max(4, min_runway / 4)));
}

void StepPrefetch()
{
    if (!g_app || g_app->files.empty()) return;
    if (HasFullGpuResidency()) return;
    const int center = PrefetchCenterFrame();
    RequestFrameWindow(center);

    if (g_app->playing)
    {
        const int target_runway = std::max(12, g_app->fps / 2);
        const int runway = CountGpuRunwayAhead(g_app->playback_index.load(), target_runway);
        if (runway < target_runway)
            PumpNearbyUploads(center, std::max(4, g_app->upload_budget_per_tick / 2));
    }
    else
    {
        PumpNearbyUploads(center, g_app->upload_budget_per_tick);
    }

    if (g_app->full_sequence_fits_gpu)
    {
        const int decoded_count = g_app->core ? g_app->core->DecodedCount() : 0;
        if (decoded_count >= static_cast<int>(g_app->files.size()))
        {
            if (!g_app->playing)
                UploadMissingGpuFrames(center, std::max(g_app->upload_budget_per_tick * 4, 64));
            else
            {
                const int playback_index = g_app->playback_index.load();
                const int seam_window = std::max(24, g_app->fps);
                const bool near_loop_seam =
                    playback_index >= std::max(0, static_cast<int>(g_app->files.size()) - seam_window);
                if (near_loop_seam)
                    UploadMissingGpuFrames(playback_index, std::max(g_app->upload_budget_per_tick * 4, 64));
                else if (CountGpuRunwayAhead(playback_index, std::max(12, g_app->fps / 2)) < std::max(12, g_app->fps / 2))
                    UploadMissingGpuFrames(center, std::max(4, g_app->upload_budget_per_tick / 2));
            }
        }
    }
}

void StartLoader()
{
    // Loader threads are owned by PlaybackCore.
}

std::optional<int> FindNextPlayableFrame()
{
    if (!g_app || g_app->files.empty()) return std::nullopt;

    const int total = static_cast<int>(g_app->files.size());
    for (int offset = 1; offset <= std::min(g_app->prefetch_ahead, total - 1); ++offset)
    {
        const int candidate = (g_app->current + offset) % total;
        if (g_app->renderer && g_app->renderer->HasFrame(static_cast<size_t>(candidate)))
            return candidate;
    }
    return std::nullopt;
}

LRESULT CALLBACK ViewportProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps {};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

std::wstring PickFolder(HWND hwnd)
{
    std::wstring result;
    IFileDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
        return result;
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    if (SUCCEEDED(dialog->Show(hwnd)))
    {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item)))
        {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
            {
                result = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
    return result;
}

void OpenFolder()
{
    const std::wstring folder = PickFolder(g_app->hwnd);
    if (folder.empty()) return;

    g_app->playing = false;
    ShutdownPlaybackThread();
    StopLoader();
    g_app->files.clear();
    g_app->current = 0;
    g_app->playback_index = 0;
    g_app->viewport_frame = 0;
    g_app->last_presented = -1;
    g_app->gpu_uploaded.clear();
    g_app->gpu_uploaded_count = 0;
    g_app->core = std::make_unique<PlaybackCore>();
    PlaybackCoreOptions core_options {};
    core_options.workers = 0;
    core_options.prefer_cuda = g_app->prefer_cuda;
    core_options.exposure = g_app->exposure;
    core_options.startup_runway = 12;
    core_options.on_frame_decoded = [hwnd = g_app->hwnd](int idx)
    {
        if (!g_app) return;
        bool expected = false;
        if (g_app->decode_notify_pending.compare_exchange_strong(expected, true))
            PostMessageW(hwnd, WM_APP + 1, static_cast<WPARAM>(idx), 0);
    };

    std::wstring probe_error;
    if (!g_app->core->Open(folder, core_options, probe_error))
    {
        MessageBoxW(g_app->hwnd, probe_error.c_str(), L"DWAB Player", MB_ICONERROR);
        g_app->core.reset();
        return;
    }

    g_app->probe = g_app->core->Probe();
    g_app->files = g_app->probe.files;
    g_app->gpu_uploaded.assign(g_app->files.size(), 0);
    if (g_app->renderer)
    {
        g_app->renderer->ConfigureFrameCapacity(
            g_app->probe.first_frame.width,
            g_app->probe.first_frame.height,
            g_app->files.size());
        const int gpu_capacity = static_cast<int>(g_app->renderer->FrameCapacity());
        g_app->full_sequence_fits_gpu = (gpu_capacity >= static_cast<int>(g_app->files.size()));
        g_app->prefetch_ahead = std::max(48, std::min(gpu_capacity - 1, 360));
        g_app->max_cpu_cached_frames = std::max(gpu_capacity * 2, 256);
        g_app->max_cached_distance = std::max(gpu_capacity * 2, 320);
        g_app->upload_budget_per_tick = (g_app->fps >= 60) ? 24 : ((g_app->fps >= 30) ? 16 : 10);
    }
    else
    {
        g_app->full_sequence_fits_gpu = false;
    }
    UpdateTimelineRange();
    SetStatus(BuildStatusText());
    StartLoader();
    UpdatePrefetchTimer();
    StepPrefetch();
    if (g_app->viewport)
        InvalidateRect(g_app->viewport, nullptr, FALSE);
}

void UpdateFrameIndex(int index)
{
    if (g_app->files.empty()) return;
    if (index < 0) index = 0;
    if (index >= static_cast<int>(g_app->files.size())) index = static_cast<int>(g_app->files.size()) - 1;
    g_app->current = index;
    g_app->playback_index = index;
    g_app->viewport_frame = index;
    LARGE_INTEGER seek_tick {};
    QueryPerformanceCounter(&seek_tick);
    g_app->seek_request_tick = seek_tick.QuadPart;
    g_app->pending_seek_latency = true;
    g_app->playback_generation.fetch_add(1);
    InvalidateRect(g_app->timeline, nullptr, FALSE);
    if (g_app->frame_label)
    {
        const std::wstring label = std::to_wstring(g_app->current);
        SetWindowTextW(g_app->frame_label, label.c_str());
    }
    if (!g_app->playing)
    {
        PrimePlaybackRunway(g_app->current, 12);
        StepPrefetch();
        g_app->last_presented = g_app->current;
        RenderCurrentFrame();
    }
    else
    {
        g_app->playback_start_frame = g_app->current;
        g_app->playback_start_tick = seek_tick.QuadPart;
        if (!HasFullGpuResidency())
        {
            RequestFrameWindow(g_app->current);
            PumpNearbyUploads(g_app->current, std::max(32, g_app->upload_budget_per_tick * 4));
        }
        if (g_app->renderer && (HasFullGpuResidency() || UploadFrameToRenderer(static_cast<size_t>(g_app->current))))
            g_app->renderer->Render(static_cast<size_t>(g_app->current));
        g_app->playback_wake_cv.notify_all();
    }
}

void SetFps(int fps)
{
    g_app->fps = fps;
    g_app->upload_budget_per_tick = (fps >= 60) ? 24 : ((fps >= 30) ? 16 : 10);
    if (g_app->playing)
        StartPlaybackThread();
    SetStatus(BuildStatusText(g_app->current));
}

void TogglePlayback()
{
    g_app->playing = !g_app->playing;
    if (g_app->playing)
        StartPlaybackThread();
    else
        PausePlayback();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        g_app->ui_font = CreateFontW(-16, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Segoe UI");
        g_app->icon_font = CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Segoe UI Symbol");

        g_app->viewport = CreateWindowW(kViewportClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, TOP_BAR_HEIGHT, 640, 360, hwnd, nullptr, nullptr, nullptr);
        HWND open = CreateWindowW(L"BUTTON", L"Open Folder", WS_CHILD | WS_VISIBLE, 12, 8, 110, 24, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OPEN)), nullptr, nullptr);
        HWND play = CreateWindowW(L"BUTTON", L"\x25B6", WS_CHILD | WS_VISIBLE, 16, 16, 34, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PLAY)), nullptr, nullptr);
        HWND prev = CreateWindowW(L"BUTTON", L"<", WS_CHILD | WS_VISIBLE, 58, 16, 34, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PREV)), nullptr, nullptr);
        HWND stop = CreateWindowW(L"BUTTON", L"\x25A0", WS_CHILD | WS_VISIBLE, 100, 16, 34, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STOP)), nullptr, nullptr);
        HWND next = CreateWindowW(L"BUTTON", L">", WS_CHILD | WS_VISIBLE, 142, 16, 34, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_NEXT)), nullptr, nullptr);
        HWND fps24 = CreateWindowW(L"BUTTON", L"24", WS_CHILD | WS_VISIBLE, 196, 16, 40, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FPS24)), nullptr, nullptr);
        HWND fps30 = CreateWindowW(L"BUTTON", L"30", WS_CHILD | WS_VISIBLE, 242, 16, 40, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FPS30)), nullptr, nullptr);
        HWND fps60 = CreateWindowW(L"BUTTON", L"60", WS_CHILD | WS_VISIBLE, 288, 16, 40, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FPS60)), nullptr, nullptr);
        g_app->frame_label = CreateWindowW(L"STATIC", L"--", WS_CHILD | WS_VISIBLE | SS_CENTER, 0, 0, 100, 20, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FRAME)), nullptr, nullptr);
        g_app->status_label = CreateWindowW(L"STATIC", g_app->status.c_str(), WS_CHILD | WS_VISIBLE, 420, 10, 700, 20, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_STATUS)), nullptr, nullptr);
        g_app->fps_label = CreateWindowW(L"STATIC", L"FPS 0 / 24", WS_CHILD | WS_VISIBLE | SS_RIGHT, 0, 0, 120, 20, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_FPS_COUNTER)), nullptr, nullptr);
        g_app->timeline = CreateWindowW(kTimelineClassName, L"", WS_CHILD | WS_VISIBLE, 12, 0, 860, 40, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TIMELINE)), nullptr, nullptr);
        SendMessageW(open, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->ui_font), TRUE);
        SendMessageW(play, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->icon_font), TRUE);
        SendMessageW(prev, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->icon_font), TRUE);
        SendMessageW(stop, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->icon_font), TRUE);
        SendMessageW(next, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->icon_font), TRUE);
        SendMessageW(fps24, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->ui_font), TRUE);
        SendMessageW(fps30, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->ui_font), TRUE);
        SendMessageW(fps60, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->ui_font), TRUE);
        SendMessageW(g_app->frame_label, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->ui_font), TRUE);
        SendMessageW(g_app->status_label, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->ui_font), TRUE);
        SendMessageW(g_app->fps_label, WM_SETFONT, reinterpret_cast<WPARAM>(g_app->ui_font), TRUE);
        UpdateTimelineRange();

        g_app->renderer = std::make_unique<D3D11Renderer>();
        std::wstring error;
        if (!g_app->renderer->Initialize(g_app->viewport, error))
        {
            MessageBoxW(hwnd, error.c_str(), L"DWAB Player", MB_ICONERROR);
            return -1;
        }
        QueryPerformanceFrequency(&g_app->qpc_frequency);
        QueryPerformanceCounter(&g_app->last_tick);
        QueryPerformanceCounter(&g_app->fps_sample_start);
        std::wstring interop_error;
        g_app->use_cuda_direct_upload = CudaSupportsInterop(interop_error);
        UpdateFpsLabel(true);
        return 0;
    }

    case WM_SIZE:
        ResizeControls(hwnd, LOWORD(lParam), HIWORD(lParam));
        if (g_app && g_app->renderer)
            g_app->renderer->Resize(LOWORD(lParam), std::max(1, HIWORD(lParam) - TOP_BAR_HEIGHT - BOTTOM_BAR_HEIGHT));
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam))
        {
        case IDC_OPEN:
            OpenFolder();
            break;
        case IDC_PLAY:
            g_app->playing = true;
            StartPlaybackThread();
            break;
        case IDC_STOP:
            g_app->playing = false;
            PausePlayback();
            break;
        case IDC_PREV:
            UpdateFrameIndex(g_app->current - 1);
            break;
        case IDC_NEXT:
            UpdateFrameIndex(g_app->current + 1);
            break;
        case IDC_FPS24:
            SetFps(24);
            break;
        case IDC_FPS30:
            SetFps(30);
            break;
        case IDC_FPS60:
            SetFps(60);
            break;
        }
        return 0;

    case WM_KEYDOWN:
        switch (wParam)
        {
        case VK_SPACE:
            TogglePlayback();
            return 0;
        case VK_LEFT:
            UpdateFrameIndex(g_app->current - 1);
            return 0;
        case VK_RIGHT:
            UpdateFrameIndex(g_app->current + 1);
            return 0;
        }
        break;

    case WM_TIMER:
        if (wParam == TIMER_PREFETCH && !g_app->files.empty())
            StepPrefetch();
        else if (wParam == TIMER_UI_SYNC && g_app->playing)
            SyncUiToViewport();
        return 0;

    case WM_APP + 3:
        UpdateFrameIndex(static_cast<int>(wParam));
        return 0;

    case WM_APP + 4:
        SetStatus(BuildStatusText(static_cast<int>(wParam)));
        UpdateFpsLabel();
        return 0;

    case WM_APP + 1:
    {
        g_app->decode_notify_pending = false;
        const int idx = (wParam != 0)
            ? static_cast<int>(wParam)
            : (g_app->core ? g_app->core->LastDecodedIndex() : -1);
        const int center = PrefetchCenterFrame();
        const int distance = CircularFrameDistance(idx, center, static_cast<int>(g_app->files.size()));
        if (!g_app->playing && idx >= 0 && distance <= std::max(12, g_app->upload_budget_per_tick * 2))
            PumpNearbyUploads(center, g_app->upload_budget_per_tick);

        const ULONGLONG now_ms = GetTickCount64();
        const ULONGLONG status_interval = g_app->playing ? 400 : 100;
        if (now_ms - g_app->last_status_update_ms >= status_interval)
        {
            SetStatus(BuildStatusText(idx));
            g_app->last_status_update_ms = now_ms;
        }
        const ULONGLONG timeline_interval = g_app->playing ? 150 : 50;
        if (now_ms - g_app->last_timeline_update_ms >= timeline_interval)
        {
            InvalidateRect(g_app->timeline, nullptr, FALSE);
            g_app->last_timeline_update_ms = now_ms;
        }
        if (!g_app->playing && idx >= 0 && (idx == g_app->current || g_app->last_presented < 0))
            RenderCurrentFrame();
        return 0;
    }

    case WM_APP + 2:
    {
        std::unique_ptr<std::wstring> error(reinterpret_cast<std::wstring*>(lParam));
        MessageBoxW(hwnd, error ? error->c_str() : L"Load error", L"DWAB Player", MB_ICONERROR);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_DESTROY:
        KillTimer(hwnd, TIMER_PLAYBACK);
        KillTimer(hwnd, TIMER_PREFETCH);
        KillTimer(hwnd, TIMER_UI_SYNC);
        ShutdownPlaybackThread();
        StopLoader();
        if (g_app->ui_font) DeleteObject(g_app->ui_font);
        if (g_app->icon_font) DeleteObject(g_app->icon_font);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_cmd)
{
    AllocConsole();
    FILE* ignored = nullptr;
    freopen_s(&ignored, "CONOUT$", "w", stdout);
    freopen_s(&ignored, "CONOUT$", "w", stderr);
    CudaLogMessage(L"DWAB Player starting");
    timeBeginPeriod(1);

    INITCOMMONCONTROLSEX icc { sizeof(icc), ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    g_app = std::make_unique<AppState>();

    WNDCLASSW wc {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"ExrPlayerNativeWindow";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    WNDCLASSW timeline_wc {};
    timeline_wc.lpfnWndProc = TimelineProc;
    timeline_wc.hInstance = instance;
    timeline_wc.lpszClassName = kTimelineClassName;
    timeline_wc.hCursor = LoadCursor(nullptr, IDC_HAND);
    RegisterClassW(&timeline_wc);

    WNDCLASSW viewport_wc {};
    viewport_wc.lpfnWndProc = ViewportProc;
    viewport_wc.hInstance = instance;
    viewport_wc.lpszClassName = kViewportClassName;
    viewport_wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&viewport_wc);

    HWND hwnd = CreateWindowW(
        wc.lpszClassName,
        L"DWAB Player",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1280,
        820,
        nullptr,
        nullptr,
        instance,
        nullptr);

    g_app->hwnd = hwnd;
    ShowWindow(hwnd, show_cmd);

    MSG msg {};
    while (GetMessageW(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    timeEndPeriod(1);
    CoUninitialize();
    return 0;
}
