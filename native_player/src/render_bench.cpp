#include "d3d11_renderer.h"
#include "playback_core.h"

#include <windows.h>
#include <mmsystem.h>

#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace
{
struct Options
{
    std::filesystem::path folder;
    int fps = 60;
    int loops = 2;
    int workers = 0;
};

LRESULT CALLBACK BenchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps {};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ParseArgs(int argc, wchar_t** argv, Options& out)
{
    if (argc < 2)
        return false;

    out.folder = argv[1];
    for (int i = 2; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        auto read_int = [&](int& target) -> bool
        {
            if (i + 1 >= argc) return false;
            target = _wtoi(argv[++i]);
            return true;
        };

        if (arg == L"--fps")
        {
            if (!read_int(out.fps)) return false;
        }
        else if (arg == L"--loops")
        {
            if (!read_int(out.loops)) return false;
        }
        else if (arg == L"--workers")
        {
            if (!read_int(out.workers)) return false;
        }
        else
        {
            return false;
        }
    }

    out.fps = std::max(1, out.fps);
    out.loops = std::max(1, out.loops);
    return true;
}

void PumpMessages()
{
    MSG msg {};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

void PrintUsage()
{
    std::wcout << L"Usage: render_bench <folder> [--fps N] [--loops N] [--workers N]\n";
}
}

int wmain(int argc, wchar_t** argv)
{
    Options options;
    if (!ParseArgs(argc, argv, options))
    {
        PrintUsage();
        return 1;
    }

    timeBeginPeriod(1);

    HINSTANCE instance = GetModuleHandleW(nullptr);
    const wchar_t* class_name = L"ExrPlayerRenderBenchWindow";
    WNDCLASSW wc {};
    wc.lpfnWndProc = BenchWndProc;
    wc.hInstance = instance;
    wc.lpszClassName = class_name;
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowW(
        class_name,
        L"render_bench",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1280,
        720,
        nullptr,
        nullptr,
        instance,
        nullptr);
    if (!hwnd)
    {
        std::wcerr << L"CreateWindow failed\n";
        timeEndPeriod(1);
        return 2;
    }

    std::wstring error;
    D3D11Renderer renderer;
    if (!renderer.Initialize(hwnd, error))
    {
        std::wcerr << L"Renderer init failed: " << error << L"\n";
        DestroyWindow(hwnd);
        timeEndPeriod(1);
        return 3;
    }

    PlaybackCoreOptions core_options;
    core_options.workers = options.workers;
    core_options.prefer_cuda = true;
    core_options.exposure = 0.0f;
    core_options.startup_runway = 12;

    PlaybackCore core;
    if (!core.Open(options.folder, core_options, error))
    {
        std::wcerr << L"Open failed: " << error << L"\n";
        DestroyWindow(hwnd);
        timeEndPeriod(1);
        return 4;
    }

    const auto decode_started = std::chrono::high_resolution_clock::now();
    if (!core.DecodeToCompletion(false))
    {
        std::wcerr << L"Decode failed: " << core.LastError() << L"\n";
        DestroyWindow(hwnd);
        timeEndPeriod(1);
        return 5;
    }
    const auto decode_ended = std::chrono::high_resolution_clock::now();

    const auto& probe = core.Probe();
    renderer.ConfigureFrameCapacity(
        probe.first_frame.width,
        probe.first_frame.height,
        probe.files.size());

    int uploaded = 0;
    for (int i = 0; i < static_cast<int>(probe.files.size()); ++i)
    {
        bool ok = core.WithDecodedFrame(i, [&](const DecodedFrame& frame) {
            return renderer.UploadFrame(static_cast<size_t>(i), frame, error);
        });
        if (!ok)
        {
            std::wcerr << L"Upload failed at frame " << i << L": " << error << L"\n";
            DestroyWindow(hwnd);
            timeEndPeriod(1);
            return 6;
        }
        core.MarkUploaded(i);
        ++uploaded;
        if ((uploaded % 32) == 0)
            PumpMessages();
    }

    const auto render_started = std::chrono::high_resolution_clock::now();
    const auto frame_step = std::chrono::duration<double>(1.0 / static_cast<double>(options.fps));
    const int total_frames = static_cast<int>(probe.files.size()) * options.loops;
    int late_frames = 0;
    double worst_present_ms = 0.0;

    for (int n = 0; n < total_frames; ++n)
    {
        const int frame_index = n % static_cast<int>(probe.files.size());
        const auto target_time = render_started + frame_step * n;
        const auto present_started = std::chrono::high_resolution_clock::now();
        renderer.Render(static_cast<size_t>(frame_index));
        const auto present_ended = std::chrono::high_resolution_clock::now();
        const double present_ms = std::chrono::duration<double, std::milli>(present_ended - present_started).count();
        worst_present_ms = std::max(worst_present_ms, present_ms);
        if (present_ended > target_time + frame_step)
            ++late_frames;
        PumpMessages();
        std::this_thread::sleep_until(target_time + frame_step);
    }

    const auto render_ended = std::chrono::high_resolution_clock::now();
    const double decode_ms = std::chrono::duration<double, std::milli>(decode_ended - decode_started).count();
    const double render_ms = std::chrono::duration<double, std::milli>(render_ended - render_started).count();
    const double render_fps = (static_cast<double>(total_frames) * 1000.0) / std::max(1.0, render_ms);

    std::wcout
        << L"Sequence: " << options.folder << L"\n"
        << L"Frames:   " << probe.files.size() << L"\n"
        << L"Size:     " << probe.first_frame.width << L"x" << probe.first_frame.height << L"\n"
        << L"Decode:   total_ms=" << std::fixed << std::setprecision(1) << decode_ms
        << L" avg_frame_ms=" << core.AverageDecodeMs() << L"\n"
        << L"Upload:   frames=" << uploaded << L"\n"
        << L"Render:   target_fps=" << options.fps
        << L" measured_fps=" << std::setprecision(2) << render_fps
        << L" late_frames=" << late_frames
        << L" worst_present_ms=" << std::setprecision(3) << worst_present_ms
        << L"\n";

    DestroyWindow(hwnd);
    timeEndPeriod(1);
    return 0;
}
