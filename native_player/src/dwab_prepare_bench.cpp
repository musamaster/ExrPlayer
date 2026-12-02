#include <exr_decoder/cuda_dwab_decoder.h>
#include "sequence_probe.h"

#include <algorithm>
#include <atomic>
#include <chrono>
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
using Clock = std::chrono::high_resolution_clock;

double MsSince(const Clock::time_point& start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

double Percentile(std::vector<double> values, double p)
{
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    const size_t index = std::min(values.size() - 1, static_cast<size_t>((values.size() - 1) * p));
    return values[index];
}

double Average(const std::vector<double>& values)
{
    if (values.empty())
        return 0.0;
    return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
}

int ToInt(const wchar_t* text, int fallback)
{
    if (!text)
        return fallback;
    try
    {
        return std::stoi(text);
    }
    catch (...)
    {
        return fallback;
    }
}

void PrintUsage()
{
    std::wcerr << L"usage: dwab_prepare_bench.exe <folder> [--start N] [--count N] [--chunk-threads N] [--workers N]\n";
}
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        PrintUsage();
        return 1;
    }

    const std::filesystem::path folder = argv[1];
    int start = 0;
    int count = 100;
    int chunk_threads = 24;
    int workers = 1;

    for (int i = 2; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if ((arg == L"--start" || arg == L"--start-frame") && i + 1 < argc)
            start = std::max(0, ToInt(argv[++i], start));
        else if ((arg == L"--count" || arg == L"--frames") && i + 1 < argc)
            count = std::max(1, ToInt(argv[++i], count));
        else if (arg == L"--chunk-threads" && i + 1 < argc)
            chunk_threads = std::max(1, ToInt(argv[++i], chunk_threads));
        else if (arg == L"--workers" && i + 1 < argc)
            workers = std::max(1, ToInt(argv[++i], workers));
        else
        {
            PrintUsage();
            return 1;
        }
    }

    SequenceProbeResult probe;
    std::wstring error;
    if (!ProbeSequenceFolder(folder, probe, error))
    {
        std::wcerr << L"probe failed: " << error << L"\n";
        return 2;
    }
    if (probe.files.empty())
    {
        std::wcerr << L"no EXR frames found\n";
        return 2;
    }

    start = std::min(start, static_cast<int>(probe.files.size()) - 1);
    count = std::min(count, static_cast<int>(probe.files.size()) - start);

    std::vector<double> total_ms;
    std::vector<double> read_ms;
    std::vector<double> cpu_ms;
    std::vector<double> ac_ms;
    std::vector<double> dc_ms;
    std::vector<double> meta_ms;

    total_ms.reserve(static_cast<size_t>(count));
    read_ms.reserve(static_cast<size_t>(count));
    cpu_ms.reserve(static_cast<size_t>(count));
    ac_ms.reserve(static_cast<size_t>(count));
    dc_ms.reserve(static_cast<size_t>(count));
    meta_ms.reserve(static_cast<size_t>(count));

    std::wcout << L"frame,totalMs,prepareMs,fileReadMs,cpuDwabDecodeMs,acHuffmanMs,dcDecodeMs,acMetaScanMs,maxChunkAcMs,maxChunkDcMs,maxChunkMetaMs,chunks,dcCount,acCount\n";

    std::mutex metrics_mutex;
    std::mutex output_mutex;
    std::atomic<int> next_frame { 0 };
    const auto wall_started = Clock::now();

    auto prepare_one = [&](int worker_index)
    {
        (void)worker_index;
        CudaDwabPreparedFrame frame;
        std::wstring local_error;
        for (;;)
        {
            const int i = next_frame.fetch_add(1, std::memory_order_relaxed);
            if (i >= count)
                break;

            const int frame_index = start + i;
            const auto mark = Clock::now();
            if (!PrepareDwabFrameCudaInput(probe.files[static_cast<size_t>(frame_index)], chunk_threads, frame, local_error))
            {
                std::scoped_lock lock(output_mutex);
                std::wcerr << L"prepare failed frame " << frame_index << L": " << local_error << L"\n";
                next_frame.store(count, std::memory_order_relaxed);
                break;
            }
            const double elapsed_ms = MsSince(mark);

            {
                std::scoped_lock lock(metrics_mutex);
                total_ms.push_back(elapsed_ms);
                read_ms.push_back(frame.read_ms);
                cpu_ms.push_back(frame.cpu_decode_ms);
                ac_ms.push_back(frame.ac_huffman_ms);
                dc_ms.push_back(frame.dc_decode_ms);
                meta_ms.push_back(frame.ac_meta_ms);
            }

            {
                std::scoped_lock lock(output_mutex);
                std::wcout << frame_index << L","
                           << std::fixed << std::setprecision(4)
                           << elapsed_ms << L","
                           << frame.prepare_ms << L","
                           << frame.read_ms << L","
                           << frame.cpu_decode_ms << L","
                           << frame.ac_huffman_ms << L","
                           << frame.dc_decode_ms << L","
                           << frame.ac_meta_ms << L","
                           << frame.max_chunk_ac_ms << L","
                           << frame.max_chunk_dc_ms << L","
                           << frame.max_chunk_meta_ms << L","
                           << frame.chunk_dc_bases.size() << L","
                           << frame.DcCount() << L","
                           << frame.AcCount() << L"\n";
            }
        }
    };

    std::vector<std::thread> worker_threads;
    worker_threads.reserve(static_cast<size_t>(workers));
    for (int worker = 0; worker < workers; ++worker)
        worker_threads.emplace_back(prepare_one, worker);
    for (std::thread& worker : worker_threads)
        worker.join();

    if (static_cast<int>(total_ms.size()) != count)
        return 3;

    auto print_summary = [](const wchar_t* name, const std::vector<double>& values)
    {
        std::wcerr << name
                   << L" avg=" << Average(values)
                   << L" p50=" << Percentile(values, 0.50)
                   << L" p90=" << Percentile(values, 0.90)
                   << L" p95=" << Percentile(values, 0.95)
                   << L" max=" << (values.empty() ? 0.0 : *std::max_element(values.begin(), values.end()))
                   << L"\n";
    };

    std::wcerr << L"summary frames=" << count
               << L" start=" << start
               << L" chunkThreads=" << chunk_threads
               << L" workers=" << workers
               << L" wallMs=" << MsSince(wall_started)
               << L" throughputFps=" << (static_cast<double>(count) * 1000.0 / std::max(0.001, MsSince(wall_started)))
               << L"\n";
    print_summary(L"total", total_ms);
    print_summary(L"read", read_ms);
    print_summary(L"cpuDecode", cpu_ms);
    print_summary(L"acHuffmanSum", ac_ms);
    print_summary(L"dcDecodeSum", dc_ms);
    print_summary(L"acMetaSum", meta_ms);
    return 0;
}
