#include "playback_core.h"

#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>

namespace
{
struct Options
{
    std::filesystem::path folder;
    int fps = 60;
    int loops = 2;
    int workers = 0;
    bool full_gpu = true;
    int startup_runway = 12;
};

void PrintUsage()
{
    std::wcout
        << L"Usage: headless_player <folder> [--fps N] [--loops N] [--workers N] [--stream-only]\n";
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
        else if (arg == L"--stream-only")
        {
            out.full_gpu = false;
        }
        else
        {
            std::wcerr << L"Unknown argument: " << arg << L"\n";
            return false;
        }
    }

    out.fps = std::max(1, out.fps);
    out.loops = std::max(1, out.loops);
    return true;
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

    PlaybackCoreOptions core_options;
    core_options.workers = options.workers;
    core_options.prefer_cuda = true;
    core_options.exposure = 0.0f;
    core_options.startup_runway = options.startup_runway;

    PlaybackCore core;
    std::wstring error;
    if (!core.Open(options.folder, core_options, error))
    {
        std::wcerr << L"Open failed: " << error << L"\n";
        return 2;
    }

    const auto decode_started = std::chrono::high_resolution_clock::now();
    if (!core.DecodeToCompletion(options.full_gpu))
    {
        std::wcerr << L"Decode failed: " << core.LastError() << L"\n";
        return 3;
    }
    const auto decode_ended = std::chrono::high_resolution_clock::now();
    const double decode_total_ms =
        std::chrono::duration<double, std::milli>(decode_ended - decode_started).count();
    const auto& probe = core.Probe();

    std::wcout
        << L"Sequence: " << options.folder << L"\n"
        << L"Frames:   " << probe.files.size() << L"\n"
        << L"Size:     " << probe.first_frame.width << L"x" << probe.first_frame.height << L"\n"
        << L"Codec:    " << probe.first_frame.compression << L"\n"
        << L"Decode:   total_ms=" << std::fixed << std::setprecision(1) << decode_total_ms
        << L" avg_frame_ms=" << core.AverageDecodeMs()
        << L" throughput_fps=" << (static_cast<double>(probe.files.size()) * 1000.0 / std::max(1.0, decode_total_ms))
        << L"\n"
        << L"Uploaded: " << core.UploadedCount() << L"/" << probe.files.size()
        << (options.full_gpu ? L" (full-gpu mode)\n" : L" (streaming mode)\n");

    const PlaybackBenchmarkResult full_result = core.RunPlaybackBenchmark(options.fps, options.loops, options.full_gpu);
    std::wcout
        << L"Playback: target_fps=" << options.fps
        << L" loops=" << options.loops
        << L" presented=" << full_result.frames_presented
        << L" drops=" << full_result.drops
        << L" elapsed_ms=" << full_result.elapsed_ms
        << L"\n";
    return 0;
}
