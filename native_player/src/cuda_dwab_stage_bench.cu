#include "sequence_probe.h"

#include <OpenEXR/openexr_attr.h>
#include <OpenEXR/openexr_chunkio.h>
#include <OpenEXR/openexr_context.h>
#include <OpenEXR/openexr_errors.h>
#include <OpenEXR/openexr_part.h>

#include <cuda_runtime.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
enum DwaCounter
{
    VERSION = 0,
    UNKNOWN_UNCOMPRESSED_SIZE,
    UNKNOWN_COMPRESSED_SIZE,
    AC_COMPRESSED_SIZE,
    DC_COMPRESSED_SIZE,
    RLE_COMPRESSED_SIZE,
    RLE_UNCOMPRESSED_SIZE,
    RLE_RAW_SIZE,
    AC_UNCOMPRESSED_COUNT,
    DC_UNCOMPRESSED_COUNT,
    AC_COMPRESSION,
    NUM_SIZES_SINGLE
};

struct Options
{
    std::filesystem::path folder = L"E:\\ExrPlayer\\TestFootage\\Front";
    int limit = 0;
    bool upload = true;
    bool touch = true;
};

struct DwaChunkSections
{
    uint64_t counters[NUM_SIZES_SINGLE] {};
    size_t rule_size = 0;
    const uint8_t* unknown = nullptr;
    const uint8_t* ac = nullptr;
    const uint8_t* dc = nullptr;
    const uint8_t* rle = nullptr;
};

struct RunningStats
{
    uint64_t bytes = 0;
    uint64_t chunks = 0;
    double h2d_ms = 0.0;
    double kernel_ms = 0.0;
};

__global__ void TouchBytesKernel(const uint8_t* data, size_t size, uint64_t* checksum)
{
    uint64_t sum = 0;
    const size_t stride = static_cast<size_t>(gridDim.x) * static_cast<size_t>(blockDim.x);
    for (size_t idx = static_cast<size_t>(blockIdx.x) * blockDim.x + threadIdx.x; idx < size; idx += stride)
        sum += static_cast<uint64_t>(data[idx]);

    __shared__ uint64_t block_sum[256];
    block_sum[threadIdx.x] = sum;
    __syncthreads();

    for (int offset = blockDim.x / 2; offset > 0; offset >>= 1)
    {
        if (threadIdx.x < offset)
            block_sum[threadIdx.x] += block_sum[threadIdx.x + offset];
        __syncthreads();
    }

    if (threadIdx.x == 0)
        atomicAdd(reinterpret_cast<unsigned long long*>(checksum), static_cast<unsigned long long>(block_sum[0]));
}

Options ParseArgs(int argc, wchar_t** argv)
{
    Options opts;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--limit" && i + 1 < argc)
            opts.limit = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--no-upload")
            opts.upload = false;
        else if (arg == L"--no-touch")
            opts.touch = false;
        else if (!arg.empty() && arg[0] != L'-')
            opts.folder = arg;
    }
    return opts;
}

std::wstring Widen(const char* text)
{
    if (!text) return L"";
    return std::wstring(text, text + std::strlen(text));
}

uint16_t ReadLE16(const uint8_t* data)
{
    return static_cast<uint16_t>(data[0] | (static_cast<uint16_t>(data[1]) << 8));
}

uint64_t ReadLE64(const uint8_t* data)
{
    uint64_t value = 0;
    for (int i = 7; i >= 0; --i)
        value = (value << 8) | static_cast<uint64_t>(data[i]);
    return value;
}

bool ParseDwaSectionsAt(const uint8_t* data, size_t size, DwaChunkSections& out)
{
    constexpr size_t header_size = static_cast<size_t>(NUM_SIZES_SINGLE) * sizeof(uint64_t);
    if (!data || size < header_size)
        return false;

    for (int i = 0; i < NUM_SIZES_SINGLE; ++i)
        out.counters[i] = ReadLE64(data + static_cast<size_t>(i) * sizeof(uint64_t));

    size_t offset = header_size;
    if (out.counters[VERSION] >= 2)
    {
        if (size < offset + sizeof(uint16_t))
            return false;
        const size_t rule_size = ReadLE16(data + offset);
        if (rule_size < sizeof(uint16_t) || size < offset + rule_size)
            return false;
        out.rule_size = rule_size;
        offset += rule_size;
    }

    const uint64_t unknown_size = out.counters[UNKNOWN_COMPRESSED_SIZE];
    const uint64_t ac_size = out.counters[AC_COMPRESSED_SIZE];
    const uint64_t dc_size = out.counters[DC_COMPRESSED_SIZE];
    const uint64_t rle_size = out.counters[RLE_COMPRESSED_SIZE];
    if (unknown_size > SIZE_MAX || ac_size > SIZE_MAX || dc_size > SIZE_MAX || rle_size > SIZE_MAX)
        return false;

    const size_t total = static_cast<size_t>(unknown_size + ac_size + dc_size + rle_size);
    if (size < offset || size - offset < total)
        return false;

    out.unknown = data + offset;
    out.ac = out.unknown + static_cast<size_t>(unknown_size);
    out.dc = out.ac + static_cast<size_t>(ac_size);
    out.rle = out.dc + static_cast<size_t>(dc_size);
    return true;
}

void CheckCuda(cudaError_t rc, const char* label)
{
    if (rc != cudaSuccess)
    {
        std::cerr << label << " failed: " << cudaGetErrorString(rc) << "\n";
        std::exit(3);
    }
}

void UploadAndTouch(
    const uint8_t* host_data,
    size_t size,
    uint8_t*& device_data,
    size_t& device_size,
    uint64_t* device_checksum,
    cudaStream_t stream,
    cudaEvent_t start,
    cudaEvent_t end,
    RunningStats& stats,
    bool do_upload,
    bool do_touch)
{
    if (size == 0)
        return;
    if (size > device_size)
    {
        if (device_data)
            cudaFree(device_data);
        device_size = size;
        CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_data), device_size), "cudaMalloc section");
    }

    if (do_upload)
    {
    CheckCuda(cudaEventRecord(start, stream), "cudaEventRecord H2D start");
    CheckCuda(cudaMemcpyAsync(device_data, host_data, size, cudaMemcpyHostToDevice, stream), "cudaMemcpyAsync section H2D");
    CheckCuda(cudaEventRecord(end, stream), "cudaEventRecord H2D end");
    CheckCuda(cudaEventSynchronize(end), "cudaEventSynchronize H2D");
    float elapsed = 0.0f;
    CheckCuda(cudaEventElapsedTime(&elapsed, start, end), "cudaEventElapsedTime H2D");
    stats.h2d_ms += elapsed;
    }

    if (do_touch && do_upload)
    {
    CheckCuda(cudaEventRecord(start, stream), "cudaEventRecord kernel start");
    TouchBytesKernel<<<256, 256, 0, stream>>>(device_data, size, device_checksum);
    CheckCuda(cudaGetLastError(), "TouchBytesKernel");
    CheckCuda(cudaEventRecord(end, stream), "cudaEventRecord kernel end");
    CheckCuda(cudaEventSynchronize(end), "cudaEventSynchronize kernel");
    float elapsed = 0.0f;
    CheckCuda(cudaEventElapsedTime(&elapsed, start, end), "cudaEventElapsedTime kernel");
    stats.kernel_ms += elapsed;
    }

    stats.bytes += static_cast<uint64_t>(size);
    ++stats.chunks;
}

void PrintStats(const wchar_t* label, const RunningStats& stats)
{
    std::wcout << label << L": "
        << std::fixed << std::setprecision(2)
        << (static_cast<double>(stats.bytes) / (1024.0 * 1024.0)) << L" MB"
        << L"  chunks " << stats.chunks
        << L"  H2D " << stats.h2d_ms << L" ms"
        << L"  kernel-touch " << stats.kernel_ms << L" ms\n";
}

bool ParseDwaSections(const uint8_t* data, size_t size, DwaChunkSections& out)
{
    if (ParseDwaSectionsAt(data, size, out))
        return true;

    // Scanline chunk reads include an 8-byte leader in this path:
    // int32 y followed by uint32 packed byte count.
    if (size > 8)
        return ParseDwaSectionsAt(data + 8, size - 8, out);
    return false;
}

std::wstring HexDumpPrefix(const uint8_t* data, size_t size, size_t offset)
{
    std::wostringstream out;
    out << L"offset " << offset << L":";
    if (offset >= size)
        return out.str();
    const size_t end = std::min(size, offset + 64);
    for (size_t i = offset; i < end; ++i)
    {
        out << L" " << std::hex << std::setw(2) << std::setfill(L'0')
            << static_cast<unsigned int>(data[i]);
    }
    return out.str();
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

    const int frame_count = opts.limit > 0
        ? std::min<int>(opts.limit, static_cast<int>(probe.files.size()))
        : static_cast<int>(probe.files.size());

    int cuda_device_count = 0;
    CheckCuda(cudaGetDeviceCount(&cuda_device_count), "cudaGetDeviceCount");
    if (cuda_device_count <= 0)
    {
        std::cerr << "No CUDA devices available.\n";
        return 3;
    }
    CheckCuda(cudaSetDevice(0), "cudaSetDevice");

    cudaStream_t stream {};
    cudaEvent_t start {};
    cudaEvent_t end {};
    CheckCuda(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking), "cudaStreamCreateWithFlags");
    CheckCuda(cudaEventCreate(&start), "cudaEventCreate start");
    CheckCuda(cudaEventCreate(&end), "cudaEventCreate end");

    uint8_t* pinned = nullptr;
    size_t pinned_size = 0;
    uint8_t* device_unknown = nullptr;
    uint8_t* device_ac = nullptr;
    uint8_t* device_dc = nullptr;
    uint8_t* device_rle = nullptr;
    size_t device_unknown_size = 0;
    size_t device_ac_size = 0;
    size_t device_dc_size = 0;
    size_t device_rle_size = 0;
    uint64_t* device_checksum = nullptr;
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_checksum), sizeof(uint64_t)), "cudaMalloc checksum");
    CheckCuda(cudaMemset(device_checksum, 0, sizeof(uint64_t)), "cudaMemset checksum");

    RunningStats unknown_stats;
    RunningStats ac_stats;
    RunningStats dc_stats;
    RunningStats rle_stats;
    uint64_t chunks = 0;
    uint64_t rule_bytes = 0;
    uint64_t ac_uncompressed_count = 0;
    uint64_t dc_uncompressed_count = 0;
    double read_ms = 0.0;
    double parse_ms = 0.0;

    const auto total_started = std::chrono::high_resolution_clock::now();
    for (int frame_index = 0; frame_index < frame_count; ++frame_index)
    {
        exr_context_t ctxt = nullptr;
        exr_context_initializer_t ctxtinit = EXR_DEFAULT_CONTEXT_INITIALIZER;
        exr_result_t rv = exr_start_read(&ctxt, probe.files[static_cast<size_t>(frame_index)].string().c_str(), &ctxtinit);
        if (rv != EXR_ERR_SUCCESS)
        {
            std::wcerr << L"exr_start_read failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
            return 4;
        }

        int32_t chunk_count = 0;
        int scanlines_per_chunk = 0;
        exr_attr_box2i_t dw {};
        rv = exr_get_chunk_count(ctxt, 0, &chunk_count);
        if (rv == EXR_ERR_SUCCESS)
            rv = exr_get_scanlines_per_chunk(ctxt, 0, &scanlines_per_chunk);
        if (rv == EXR_ERR_SUCCESS)
            rv = exr_get_data_window(ctxt, 0, &dw);
        if (rv != EXR_ERR_SUCCESS)
        {
            std::wcerr << L"chunk query failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
            exr_finish(&ctxt);
            return 5;
        }

        for (int chunk = 0; chunk < chunk_count; ++chunk)
        {
            exr_chunk_info_t cinfo {};
            const int y = dw.min.y + (chunk * scanlines_per_chunk);
            rv = exr_read_scanline_chunk_info(ctxt, 0, y, &cinfo);
            if (rv != EXR_ERR_SUCCESS)
            {
                std::wcerr << L"chunk info failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
                exr_finish(&ctxt);
                return 6;
            }

            const size_t packed_size = static_cast<size_t>(cinfo.packed_size);
            if (packed_size > pinned_size)
            {
                if (pinned)
                    cudaFreeHost(pinned);
                pinned_size = packed_size;
                CheckCuda(cudaHostAlloc(reinterpret_cast<void**>(&pinned), pinned_size, cudaHostAllocDefault), "cudaHostAlloc");
            }

            const auto read_started = std::chrono::high_resolution_clock::now();
            rv = exr_read_chunk(ctxt, 0, &cinfo, pinned);
            const auto read_ended = std::chrono::high_resolution_clock::now();
            if (rv != EXR_ERR_SUCCESS)
            {
                std::wcerr << L"chunk read failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
                exr_finish(&ctxt);
                return 7;
            }
            read_ms += std::chrono::duration<double, std::milli>(read_ended - read_started).count();

            DwaChunkSections sections;
            const auto parse_started = std::chrono::high_resolution_clock::now();
            if (!ParseDwaSections(pinned, packed_size, sections))
            {
                std::wcerr << L"DWAB section parse failed at frame " << frame_index << L" chunk " << chunk << L"\n";
                std::wcerr << HexDumpPrefix(pinned, packed_size, 0) << L"\n";
                std::wcerr << HexDumpPrefix(pinned, packed_size, 8) << L"\n";
                std::wcerr << HexDumpPrefix(pinned, packed_size, 16) << L"\n";
                exr_finish(&ctxt);
                return 8;
            }
            const auto parse_ended = std::chrono::high_resolution_clock::now();
            parse_ms += std::chrono::duration<double, std::milli>(parse_ended - parse_started).count();

            rule_bytes += sections.rule_size;
            ac_uncompressed_count += sections.counters[AC_UNCOMPRESSED_COUNT];
            dc_uncompressed_count += sections.counters[DC_UNCOMPRESSED_COUNT];

            UploadAndTouch(
                sections.unknown,
                static_cast<size_t>(sections.counters[UNKNOWN_COMPRESSED_SIZE]),
                device_unknown,
                device_unknown_size,
                device_checksum,
                stream,
                start,
                end,
                unknown_stats,
                opts.upload,
                opts.touch);
            UploadAndTouch(
                sections.ac,
                static_cast<size_t>(sections.counters[AC_COMPRESSED_SIZE]),
                device_ac,
                device_ac_size,
                device_checksum,
                stream,
                start,
                end,
                ac_stats,
                opts.upload,
                opts.touch);
            UploadAndTouch(
                sections.dc,
                static_cast<size_t>(sections.counters[DC_COMPRESSED_SIZE]),
                device_dc,
                device_dc_size,
                device_checksum,
                stream,
                start,
                end,
                dc_stats,
                opts.upload,
                opts.touch);
            UploadAndTouch(
                sections.rle,
                static_cast<size_t>(sections.counters[RLE_COMPRESSED_SIZE]),
                device_rle,
                device_rle_size,
                device_checksum,
                stream,
                start,
                end,
                rle_stats,
                opts.upload,
                opts.touch);
            ++chunks;
        }

        exr_finish(&ctxt);
    }

    uint64_t checksum = 0;
    CheckCuda(cudaMemcpy(&checksum, device_checksum, sizeof(uint64_t), cudaMemcpyDeviceToHost), "cudaMemcpy checksum");
    const auto total_ended = std::chrono::high_resolution_clock::now();
    const double total_ms = std::chrono::duration<double, std::milli>(total_ended - total_started).count();

    std::wcout << L"DWAB CUDA stage bench\n";
    std::wcout << L"Frames: " << frame_count << L"/" << probe.files.size()
        << L"  chunks " << chunks
        << L"  total " << std::fixed << std::setprecision(2) << total_ms << L" ms"
        << L"  fps " << (static_cast<double>(frame_count) * 1000.0 / std::max(1.0, total_ms)) << L"\n";
    std::wcout << L"Read " << read_ms << L" ms  parse " << parse_ms << L" ms"
        << L"  rule KB " << (static_cast<double>(rule_bytes) / 1024.0)
        << L"  AC elems " << ac_uncompressed_count
        << L"  DC elems " << dc_uncompressed_count << L"\n";
    PrintStats(L"unknown", unknown_stats);
    PrintStats(L"ac", ac_stats);
    PrintStats(L"dc", dc_stats);
    PrintStats(L"rle", rle_stats);
    std::wcout << L"checksum " << checksum << L"\n";

    cudaEventDestroy(start);
    cudaEventDestroy(end);
    cudaStreamDestroy(stream);
    if (device_checksum) cudaFree(device_checksum);
    if (device_unknown) cudaFree(device_unknown);
    if (device_ac) cudaFree(device_ac);
    if (device_dc) cudaFree(device_dc);
    if (device_rle) cudaFree(device_rle);
    if (pinned) cudaFreeHost(pinned);
    return 0;
}
