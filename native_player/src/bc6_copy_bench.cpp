#include "d3d12_shared_ring.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace
{
using Clock = std::chrono::high_resolution_clock;

double MsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

template <typename T>
T Percentile(std::vector<T> values, double p)
{
    if (values.empty())
        return T {};
    std::sort(values.begin(), values.end());
    const size_t index = std::min(
        values.size() - 1,
        static_cast<size_t>((values.size() - 1) * p));
    return values[index];
}

void FillPayload(std::vector<uint8_t>& payload, int frame_index)
{
    uint32_t x = 0x9e3779b9u ^ static_cast<uint32_t>(frame_index * 747796405u);
    for (uint8_t& byte : payload)
    {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        byte = static_cast<uint8_t>(x & 0xffu);
    }
}

bool RunBench(int width, int height, int count)
{
    std::wstring error;
    D3D12SharedTextureRing ring;
    const std::wstring name = L"Local\\DwabBc6CopyBench_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(count);
    if (!ring.Initialize(
            width,
            height,
            static_cast<size_t>(count),
            name,
            D3D12SharedTextureRing::OutputFormat::Bc6u,
            1,
            error))
    {
        std::wcerr << L"initialize failed count=" << count << L": " << error << L"\n";
        return false;
    }

    const size_t payload_bytes = static_cast<size_t>(ring.Bc6PayloadBytes());
    std::vector<std::vector<uint8_t>> payloads(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        payloads[static_cast<size_t>(i)].resize(payload_bytes);
        FillPayload(payloads[static_cast<size_t>(i)], i);
    }

    std::vector<double> upload_ms;
    upload_ms.reserve(static_cast<size_t>(count));

    const auto started = Clock::now();
    for (int i = 0; i < count; ++i)
    {
        if (!ring.UploadBc6PayloadToSlot(
                static_cast<size_t>(i),
                i,
                payloads[static_cast<size_t>(i)],
                error))
        {
            std::wcerr << L"upload failed count=" << count << L" frame=" << i << L": " << error << L"\n";
            return false;
        }
        upload_ms.push_back(ring.LastUploadMs());
    }
    const double total_ms = MsSince(started);
    const double sum_ms = std::accumulate(upload_ms.begin(), upload_ms.end(), 0.0);
    const double avg_ms = upload_ms.empty() ? 0.0 : sum_ms / static_cast<double>(upload_ms.size());
    const double payload_mib = static_cast<double>(payload_bytes) / (1024.0 * 1024.0);
    const double total_gib = (payload_mib * static_cast<double>(count)) / 1024.0;
    const double gib_per_sec = total_ms > 0.0 ? (total_gib / (total_ms / 1000.0)) : 0.0;

    std::cout << std::fixed << std::setprecision(3)
              << "count=" << count
              << " width=" << width
              << " height=" << height
              << " payloadMiB=" << payload_mib
              << " totalGiB=" << total_gib
              << " totalMs=" << total_ms
              << " avgMs=" << avg_ms
              << " p50Ms=" << Percentile(upload_ms, 0.50)
              << " p90Ms=" << Percentile(upload_ms, 0.90)
              << " p95Ms=" << Percentile(upload_ms, 0.95)
              << " maxMs=" << Percentile(upload_ms, 1.00)
              << " GiBps=" << gib_per_sec
              << "\n";
    return true;
}
}

int wmain(int argc, wchar_t** argv)
{
    int width = 4156;
    int height = 4608;
    if (argc >= 3)
    {
        width = std::max(1, _wtoi(argv[1]));
        height = std::max(1, _wtoi(argv[2]));
    }

    bool ok = true;
    for (int count : { 50, 100, 500 })
        ok = RunBench(width, height, count) && ok;
    return ok ? 0 : 1;
}
