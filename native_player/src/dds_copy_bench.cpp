#include "d3d12_shared_ring.h"
#include "sequence_probe.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace
{
using Clock = std::chrono::high_resolution_clock;

struct Sample
{
    double read_ms = 0.0;
    double pad_ms = 0.0;
    double upload_ms = 0.0;
    double total_ms = 0.0;
};

enum class BenchMode
{
    VectorUpload,
    DirectUploadRead,
    DirectStorage
};

double MsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

double Percentile(std::vector<double> values, double p)
{
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    const size_t index = std::min(
        values.size() - 1,
        static_cast<size_t>((values.size() - 1) * p));
    return values[index];
}

double Average(const std::vector<double>& values)
{
    if (values.empty())
        return 0.0;
    return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
}

uint32_t AlignUploadPitch256(uint32_t value)
{
    return (value + 255u) & ~255u;
}

bool ReadDdsBc6Payload(
    const std::filesystem::path& path,
    const SequenceFrameInfo& frame,
    uint32_t tight_row_pitch,
    uint32_t upload_row_pitch,
    uint32_t block_rows,
    std::vector<uint8_t>& out_payload,
    double& out_read_ms,
    double& out_pad_ms)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;

    const auto read_started = Clock::now();
    file.seekg(static_cast<std::streamoff>(frame.payload_offset), std::ios::beg);
    if (tight_row_pitch == upload_row_pitch)
    {
        out_payload.resize(static_cast<size_t>(frame.payload_bytes));
        file.read(reinterpret_cast<char*>(out_payload.data()), static_cast<std::streamsize>(out_payload.size()));
        if (!file)
            return false;
        out_read_ms = MsSince(read_started);
        out_pad_ms = 0.0;
        return true;
    }

    std::vector<uint8_t> tight(static_cast<size_t>(frame.payload_bytes));
    file.read(reinterpret_cast<char*>(tight.data()), static_cast<std::streamsize>(tight.size()));
    if (!file)
        return false;
    out_read_ms = MsSince(read_started);

    const auto pad_started = Clock::now();
    out_payload.assign(static_cast<size_t>(upload_row_pitch) * block_rows, 0);
    for (uint32_t row = 0; row < block_rows; ++row)
    {
        std::memcpy(
            out_payload.data() + static_cast<size_t>(row) * upload_row_pitch,
            tight.data() + static_cast<size_t>(row) * tight_row_pitch,
            tight_row_pitch);
    }
    out_pad_ms = MsSince(pad_started);
    return true;
}

void PrintStats(const char* label, const std::vector<double>& values)
{
    std::cout << label
              << " avg=" << Average(values)
              << " p50=" << Percentile(values, 0.50)
              << " p90=" << Percentile(values, 0.90)
              << " p95=" << Percentile(values, 0.95)
              << " max=" << Percentile(values, 1.00);
}

const char* BenchModeName(BenchMode mode)
{
    switch (mode)
    {
    case BenchMode::DirectUploadRead: return "direct-upload-read";
    case BenchMode::DirectStorage: return "direct-storage-texture";
    case BenchMode::VectorUpload:
    default: return "vector-read-upload";
    }
}

bool RunBench(const std::filesystem::path& folder, int start_frame, int count, int ring_slots, BenchMode mode)
{
    SequenceProbeResult probe;
    std::wstring error;
    if (!ProbeSequenceFolder(folder, probe, error))
    {
        std::wcerr << L"probe failed: " << error << L"\n";
        return false;
    }
    if (!probe.is_dds_bc6u)
    {
        std::wcerr << L"folder is not a DX10 BC6U DDS sequence\n";
        return false;
    }
    if (probe.files.empty())
    {
        std::wcerr << L"no DDS files found\n";
        return false;
    }

    const int frame_count = static_cast<int>(probe.files.size());
    start_frame = std::clamp(start_frame, 0, frame_count - 1);
    count = std::clamp(count, 1, frame_count - start_frame);
    ring_slots = std::clamp(ring_slots, 1, count);

    D3D12SharedTextureRing ring;
    const std::wstring stream_name =
        L"Local\\DdsCopyBench_" +
        std::to_wstring(GetCurrentProcessId()) +
        L"_" +
        std::to_wstring(GetTickCount64() & 0xffffffull);
    if (!ring.Initialize(
            probe.first_frame.width,
            probe.first_frame.height,
            static_cast<size_t>(ring_slots),
            stream_name,
            D3D12SharedTextureRing::OutputFormat::Bc6u,
            1,
            error))
    {
        std::wcerr << L"ring initialize failed: " << error << L"\n";
        return false;
    }

    const uint32_t blocks_wide = static_cast<uint32_t>((probe.first_frame.width + 3) / 4);
    const uint32_t block_rows = static_cast<uint32_t>((probe.first_frame.height + 3) / 4);
    const uint32_t tight_row_pitch = blocks_wide * 16u;
    const uint32_t upload_row_pitch = AlignUploadPitch256(tight_row_pitch);
    const size_t upload_payload_bytes = static_cast<size_t>(ring.Bc6PayloadBytes());
    if (mode == BenchMode::DirectStorage)
    {
        if (!ring.PrimeDirectStorage(error))
        {
            std::wcerr << L"DirectStorage prime failed: " << error << L"\n";
            return false;
        }
    }

    std::vector<double> read_ms;
    std::vector<double> pad_ms;
    std::vector<double> upload_ms;
    std::vector<double> total_ms;
    read_ms.reserve(static_cast<size_t>(count));
    pad_ms.reserve(static_cast<size_t>(count));
    upload_ms.reserve(static_cast<size_t>(count));
    total_ms.reserve(static_cast<size_t>(count));

    std::vector<uint8_t> payload;
    const auto bench_started = Clock::now();
    for (int i = 0; i < count; ++i)
    {
        const int frame_index = start_frame + i;
        double read = 0.0;
        double pad = 0.0;
        const auto total_started = Clock::now();
        bool upload_ok = false;
        std::wstring upload_error;
        if (mode == BenchMode::DirectStorage)
        {
            const auto read_started = Clock::now();
            upload_ok = ring.UploadBc6DdsFileToSlot(
                static_cast<size_t>(i % ring_slots),
                frame_index,
                probe.files[static_cast<size_t>(frame_index)],
                probe.first_frame.payload_offset,
                probe.first_frame.payload_bytes,
                upload_error);
            read = MsSince(read_started);
        }
        else if (mode == BenchMode::DirectUploadRead && tight_row_pitch == upload_row_pitch)
        {
            std::ifstream file(probe.files[static_cast<size_t>(frame_index)], std::ios::binary);
            if (!file)
            {
                std::wcerr << L"open failed frame=" << frame_index << L"\n";
                return false;
            }
            upload_ok = ring.UploadBc6PayloadToSlot(
                static_cast<size_t>(i % ring_slots),
                frame_index,
                [&](void* dst, size_t byte_count, std::wstring& fill_error) {
                    if (byte_count != static_cast<size_t>(probe.first_frame.payload_bytes))
                    {
                        fill_error = L"DDS payload size does not match direct upload size.";
                        return false;
                    }
                    const auto read_started = Clock::now();
                    file.seekg(static_cast<std::streamoff>(probe.first_frame.payload_offset), std::ios::beg);
                    file.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(byte_count));
                    read = MsSince(read_started);
                    if (!file)
                    {
                        fill_error = L"DDS direct upload read failed.";
                        return false;
                    }
                    return true;
                },
                upload_error);
        }
        else
        {
            if (!ReadDdsBc6Payload(
                    probe.files[static_cast<size_t>(frame_index)],
                    probe.first_frame,
                    tight_row_pitch,
                    upload_row_pitch,
                    block_rows,
                    payload,
                    read,
                    pad))
            {
                std::wcerr << L"read failed frame=" << frame_index << L"\n";
                return false;
            }
            if (payload.size() != upload_payload_bytes)
            {
                std::wcerr << L"payload size mismatch frame=" << frame_index
                           << L" got=" << payload.size()
                           << L" expected=" << upload_payload_bytes << L"\n";
                return false;
            }
            upload_ok = ring.UploadBc6PayloadToSlot(
                static_cast<size_t>(i % ring_slots),
                frame_index,
                payload,
                upload_error);
        }
        if (!upload_ok)
        {
            std::wcerr << L"upload failed frame=" << frame_index << L": " << upload_error << L"\n";
            return false;
        }
        read_ms.push_back(read);
        pad_ms.push_back(pad);
        upload_ms.push_back(mode == BenchMode::VectorUpload ? ring.LastUploadMs() : std::max(0.0, ring.LastUploadMs() - read));
        total_ms.push_back(MsSince(total_started));
    }
    const double wall_ms = MsSince(bench_started);
    const double tight_mib = static_cast<double>(probe.first_frame.payload_bytes) / (1024.0 * 1024.0);
    const double upload_mib = static_cast<double>(upload_payload_bytes) / (1024.0 * 1024.0);

    std::cout << std::fixed << std::setprecision(3)
              << "folder=\"" << folder.string() << "\""
              << " frames=" << frame_count
              << " start=" << start_frame
              << " count=" << count
              << " slots=" << ring_slots
              << " mode=" << BenchModeName(mode)
              << " size=" << probe.first_frame.width << "x" << probe.first_frame.height
              << " tightMiB=" << tight_mib
              << " uploadMiB=" << upload_mib
              << " wallMs=" << wall_ms
              << "\n";
    PrintStats("readMs", read_ms);
    std::cout << "\n";
    PrintStats("padMs", pad_ms);
    std::cout << "\n";
    PrintStats("uploadMs", upload_ms);
    std::cout << "\n";
    PrintStats("totalMs", total_ms);
    std::cout << "\n";
    return true;
}
}

int wmain(int argc, wchar_t** argv)
{
    std::filesystem::path folder = L"E:\\ExrPlayer\\TestFootage\\dds";
    int start_frame = 0;
    int count = 500;
    int ring_slots = 64;
    BenchMode mode = BenchMode::VectorUpload;

    if (argc >= 2)
        folder = argv[1];
    if (argc >= 3)
        start_frame = std::max(0, _wtoi(argv[2]));
    if (argc >= 4)
        count = std::max(1, _wtoi(argv[3]));
    if (argc >= 5)
        ring_slots = std::max(1, _wtoi(argv[4]));
    if (argc >= 6)
    {
        const std::wstring mode_arg = argv[5];
        if (mode_arg == L"direct")
            mode = BenchMode::DirectUploadRead;
        else if (mode_arg == L"dstorage" || mode_arg == L"directstorage")
            mode = BenchMode::DirectStorage;
    }

    return RunBench(folder, start_frame, count, ring_slots, mode) ? 0 : 1;
}
