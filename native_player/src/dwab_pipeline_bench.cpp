#include "cuda_dwab_decoder.h"
#include "sequence_probe.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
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
    int limit = 120;
    int cpu_workers = 12;
    int chunk_threads = 1;
    int inflight = 20;
    bool gpu_only = true;
};

Options ParseArgs(int argc, wchar_t** argv)
{
    Options opts;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--limit" && i + 1 < argc)
            opts.limit = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--cpu-workers" && i + 1 < argc)
            opts.cpu_workers = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--chunk-threads" && i + 1 < argc)
            opts.chunk_threads = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--inflight" && i + 1 < argc)
            opts.inflight = std::max(2, _wtoi(argv[++i]));
        else if (arg == L"--download")
            opts.gpu_only = false;
        else if (!arg.empty() && arg[0] != L'-')
            opts.folder = arg;
    }
    return opts;
}

double MsSince(std::chrono::high_resolution_clock::time_point started)
{
    return std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - started).count();
}

double Average(const std::vector<double>& values)
{
    if (values.empty())
        return 0.0;
    return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
}

double Percentile(std::vector<double> values, double p)
{
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    const size_t index = std::min(
        values.size() - 1,
        static_cast<size_t>(p * static_cast<double>(values.size() - 1)));
    return values[index];
}
}

int wmain(int argc, wchar_t** argv)
{
    const Options opts = ParseArgs(argc, argv);

    SequenceProbeResult probe;
    std::wstring error;
    if (!ProbeSequenceFolder(opts.folder, probe, error))
    {
        std::wcerr << L"Probe failed: " << error << L"\n";
        return 2;
    }

    const int frame_count = std::min<int>(
        std::max(1, opts.limit),
        static_cast<int>(probe.files.size()));

    const int slot_count = std::max(opts.inflight, opts.cpu_workers + 1);
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> slots;
    slots.reserve(static_cast<size_t>(slot_count));
    for (int i = 0; i < slot_count; ++i)
        slots.push_back(std::make_shared<CudaDwabPreparedFrame>());

    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> prepared(static_cast<size_t>(frame_count));
    std::vector<int> prepared_slot(static_cast<size_t>(frame_count), -1);
    std::vector<bool> ready(static_cast<size_t>(frame_count), false);
    std::vector<bool> failed(static_cast<size_t>(frame_count), false);
    std::vector<double> prepare_ms(static_cast<size_t>(frame_count), 0.0);
    std::vector<double> gpu_ms(static_cast<size_t>(frame_count), 0.0);
    std::vector<double> wait_ms(static_cast<size_t>(frame_count), 0.0);

    std::atomic<int> next_prepare { 0 };
    std::atomic<int> failures { 0 };
    std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable free_cv;
    std::vector<int> free_slots;
    free_slots.reserve(static_cast<size_t>(slot_count));
    for (int i = 0; i < slot_count; ++i)
        free_slots.push_back(i);

    const auto total_started = std::chrono::high_resolution_clock::now();
    std::vector<std::thread> cpu_threads;
    cpu_threads.reserve(static_cast<size_t>(opts.cpu_workers));
    for (int worker = 0; worker < opts.cpu_workers; ++worker)
    {
        cpu_threads.emplace_back([&] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            for (;;)
            {
                int slot_id = -1;
                std::shared_ptr<CudaDwabPreparedFrame> frame;
                {
                    std::unique_lock lock(mutex);
                    free_cv.wait(lock, [&] { return !free_slots.empty(); });
                    slot_id = free_slots.back();
                    free_slots.pop_back();
                    frame = slots[static_cast<size_t>(slot_id)];
                }

                const int index = next_prepare.fetch_add(1, std::memory_order_relaxed);
                if (index >= frame_count)
                {
                    {
                        std::scoped_lock lock(mutex);
                        free_slots.push_back(slot_id);
                    }
                    free_cv.notify_one();
                    break;
                }

                std::wstring local_error;
                const bool ok = PrepareDwabFrameCudaInput(
                    probe.files[static_cast<size_t>(index)],
                    opts.chunk_threads,
                    *frame,
                    local_error);
                {
                    std::scoped_lock lock(mutex);
                    if (ok)
                    {
                        prepare_ms[static_cast<size_t>(index)] = frame->prepare_ms;
                        prepared[static_cast<size_t>(index)] = frame;
                        prepared_slot[static_cast<size_t>(index)] = slot_id;
                    }
                    else
                    {
                        failed[static_cast<size_t>(index)] = true;
                        ++failures;
                        free_slots.push_back(slot_id);
                        std::wcerr << L"Prepare failed at " << index << L": " << local_error << L"\n";
                    }
                    ready[static_cast<size_t>(index)] = true;
                }
                cv.notify_all();
                free_cv.notify_one();
            }
        });
    }

    for (int index = 0; index < frame_count; ++index)
    {
        const auto wait_started = std::chrono::high_resolution_clock::now();
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return ready[static_cast<size_t>(index)]; });
            wait_ms[static_cast<size_t>(index)] = MsSince(wait_started);
            if (!failed[static_cast<size_t>(index)])
                frame = std::move(prepared[static_cast<size_t>(index)]);
        }

        if (!frame)
            continue;

        const auto gpu_started = std::chrono::high_resolution_clock::now();
        DecodedFrame decoded;
        std::wstring local_error;
        if (!ReconstructPreparedDwabFrameCuda(*frame, opts.gpu_only, decoded, local_error))
        {
            ++failures;
            std::wcerr << L"GPU reconstruct failed at " << index << L": " << local_error << L"\n";
        }
        else
        {
            gpu_ms[static_cast<size_t>(index)] = MsSince(gpu_started);
        }

        {
            std::scoped_lock lock(mutex);
            const int slot_id = prepared_slot[static_cast<size_t>(index)];
            if (slot_id >= 0)
                free_slots.push_back(slot_id);
        }
        frame.reset();
        free_cv.notify_one();
    }

    for (auto& thread : cpu_threads)
        thread.join();

    const double total_ms = MsSince(total_started);
    std::wcout << L"DWAB split pipeline bench\n";
    std::wcout << L"Frames: " << frame_count << L"/" << probe.files.size()
        << L"  size " << probe.first_frame.width << L"x" << probe.first_frame.height
        << L"  cpuWorkers " << opts.cpu_workers
        << L"  chunkThreads " << opts.chunk_threads
        << L"  inflight " << slot_count
        << L"  gpuOnly " << (opts.gpu_only ? L"yes" : L"no") << L"\n";
    std::wcout << std::fixed << std::setprecision(2)
        << L"Total " << total_ms << L" ms, "
        << (static_cast<double>(frame_count) * 1000.0 / std::max(1.0, total_ms))
        << L" fps throughput"
        << L"  failures " << failures.load() << L"\n";
    std::wcout << L"Prepare ms avg/p50/p90/p99: "
        << Average(prepare_ms) << L" / "
        << Percentile(prepare_ms, 0.50) << L" / "
        << Percentile(prepare_ms, 0.90) << L" / "
        << Percentile(prepare_ms, 0.99) << L"\n";
    std::wcout << L"GPU ms avg/p50/p90/p99: "
        << Average(gpu_ms) << L" / "
        << Percentile(gpu_ms, 0.50) << L" / "
        << Percentile(gpu_ms, 0.90) << L" / "
        << Percentile(gpu_ms, 0.99) << L"\n";
    std::wcout << L"GPU wait ms avg/p50/p90/p99: "
        << Average(wait_ms) << L" / "
        << Percentile(wait_ms, 0.50) << L" / "
        << Percentile(wait_ms, 0.90) << L" / "
        << Percentile(wait_ms, 0.99) << L"\n";

    return failures.load() == 0 ? 0 : 1;
}
