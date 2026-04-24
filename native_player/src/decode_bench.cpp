#include "exr_loader.h"
#include "sequence_probe.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace
{
struct Options
{
    std::filesystem::path folder = L"E:\\ExrPlayer\\TestFootage\\Front";
    int workers = 0;
    int limit = 0;
    int passes = 1;
    bool imf_only = false;
    bool rgb_packed = false;
    bool keep_pixels = false;
};

std::wstring Widen(const char* text)
{
    if (!text) return L"";
    return std::wstring(text, text + std::strlen(text));
}

Options ParseArgs(int argc, wchar_t** argv)
{
    Options opts;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--workers" && i + 1 < argc)
            opts.workers = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--limit" && i + 1 < argc)
            opts.limit = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--passes" && i + 1 < argc)
            opts.passes = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--imf")
            opts.imf_only = true;
        else if (arg == L"--rgb-packed")
            opts.rgb_packed = true;
        else if (arg == L"--keep-pixels")
            opts.keep_pixels = true;
        else if (!arg.empty() && arg[0] != L'-')
            opts.folder = arg;
    }
    return opts;
}

void PrintUsage()
{
    std::wcout
        << L"decode_bench [folder] [--workers N] [--limit N] [--passes N] [--imf] [--rgb-packed] [--keep-pixels]\n";
}
}

int wmain(int argc, wchar_t** argv)
{
    const Options opts = ParseArgs(argc, argv);
    if (opts.imf_only)
        _putenv_s("EXR_PLAYER_DISABLE_CORE", "1");
    if (opts.rgb_packed)
        _putenv_s("EXR_PLAYER_CORE_RGB_PACKED", "1");

    SequenceProbeResult probe;
    std::wstring error;
    if (!ProbeSequenceFolder(opts.folder, probe, error))
    {
        std::wcerr << L"Probe failed: " << error << L"\n";
        PrintUsage();
        return 2;
    }

    const int frame_count = opts.limit > 0
        ? std::min<int>(opts.limit, static_cast<int>(probe.files.size()))
        : static_cast<int>(probe.files.size());
    const unsigned int hw = std::thread::hardware_concurrency();
    const int workers = opts.workers > 0
        ? opts.workers
        : std::max(1u, std::min(16u, hw > 0 ? hw / 2 : 8u));

    std::wcout << L"Sequence: " << opts.folder << L"\n";
    std::wcout << L"Frames: " << frame_count << L"/" << probe.files.size()
        << L"  Size: " << probe.first_frame.width << L"x" << probe.first_frame.height
        << L"  Compression: " << probe.first_frame.compression
        << L"  Workers: " << workers
        << L"  Mode: " << (opts.imf_only ? L"ImfInputFile" : (opts.rgb_packed ? L"OpenEXRCore RGB packed" : L"OpenEXRCore"))
        << L"\n";

    std::vector<double> all_frame_ms;
    all_frame_ms.reserve(static_cast<size_t>(frame_count) * static_cast<size_t>(opts.passes));
    std::atomic<int> failures { 0 };
    std::atomic<uint64_t> checksum { 0 };

    const auto total_started = std::chrono::high_resolution_clock::now();
    for (int pass = 0; pass < opts.passes; ++pass)
    {
        std::atomic<int> next_index { 0 };
        std::mutex times_mutex;
        std::vector<double> pass_frame_ms;
        pass_frame_ms.reserve(frame_count);

        const auto pass_started = std::chrono::high_resolution_clock::now();
        std::vector<std::thread> threads;
        threads.reserve(static_cast<size_t>(workers));
        for (int worker = 0; worker < workers; ++worker)
        {
            threads.emplace_back([&, worker] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                for (;;)
                {
                    const int index = next_index.fetch_add(1);
                    if (index >= frame_count)
                        break;

                    DecodedFrame frame;
                    std::wstring local_error;
                    if (!LoadExrFrame(probe.files[static_cast<size_t>(index)], 0.0f, false, false, frame, local_error))
                    {
                        ++failures;
                        std::wcerr << L"Decode failed at " << index << L": " << local_error << L"\n";
                        continue;
                    }

                    if (!frame.rgba_half.empty())
                    {
                        const size_t mid = frame.rgba_half.size() / 2;
                        checksum.fetch_add(
                            static_cast<uint64_t>(frame.rgba_half.front()) +
                            static_cast<uint64_t>(frame.rgba_half[mid]) +
                            static_cast<uint64_t>(frame.rgba_half.back()));
                    }

                    if (!opts.keep_pixels)
                    {
                        frame.rgba_half.clear();
                        frame.rgba_half.shrink_to_fit();
                    }

                    std::scoped_lock lock(times_mutex);
                    pass_frame_ms.push_back(frame.decode_ms);
                }
            });
        }

        for (auto& thread : threads)
            thread.join();

        const auto pass_ended = std::chrono::high_resolution_clock::now();
        const double pass_ms = std::chrono::duration<double, std::milli>(pass_ended - pass_started).count();
        {
            std::scoped_lock lock(times_mutex);
            all_frame_ms.insert(all_frame_ms.end(), pass_frame_ms.begin(), pass_frame_ms.end());
        }
        std::wcout << L"Pass " << (pass + 1) << L": "
            << std::fixed << std::setprecision(2)
            << pass_ms << L" ms total, "
            << (static_cast<double>(frame_count) * 1000.0 / std::max(1.0, pass_ms)) << L" fps throughput\n";
    }

    const auto total_ended = std::chrono::high_resolution_clock::now();
    const double total_ms = std::chrono::duration<double, std::milli>(total_ended - total_started).count();

    std::sort(all_frame_ms.begin(), all_frame_ms.end());
    const auto percentile = [&](double p) -> double {
        if (all_frame_ms.empty()) return 0.0;
        const size_t idx = std::min(
            all_frame_ms.size() - 1,
            static_cast<size_t>(p * static_cast<double>(all_frame_ms.size() - 1)));
        return all_frame_ms[idx];
    };
    const double avg = all_frame_ms.empty()
        ? 0.0
        : std::accumulate(all_frame_ms.begin(), all_frame_ms.end(), 0.0) / static_cast<double>(all_frame_ms.size());

    std::wcout << L"Total: " << std::fixed << std::setprecision(2)
        << total_ms << L" ms, "
        << (static_cast<double>(frame_count * opts.passes) * 1000.0 / std::max(1.0, total_ms))
        << L" fps throughput\n";
    std::wcout << L"Per-frame decode ms avg/p50/p90/p99: "
        << avg << L" / " << percentile(0.50) << L" / " << percentile(0.90) << L" / " << percentile(0.99) << L"\n";
    std::wcout << L"Checksum: " << checksum.load() << L"  Failures: " << failures.load() << L"\n";
    return failures.load() == 0 ? 0 : 1;
}
