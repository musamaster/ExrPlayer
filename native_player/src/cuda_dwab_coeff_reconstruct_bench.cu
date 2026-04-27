#include "sequence_probe.h"

#include <OpenEXR/openexr_attr.h>
#include <OpenEXR/openexr_chunkio.h>
#include <OpenEXR/openexr_context.h>
#include <OpenEXR/openexr_errors.h>
#include <OpenEXR/openexr_part.h>

extern "C" {
#include "internal_huf.h"
}

#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <libdeflate.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <thread>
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
    int limit = 8;
    int passes = 4;
    int workers = 0;
};

struct DwaChunkSections
{
    uint64_t counters[NUM_SIZES_SINGLE] {};
    const uint8_t* ac = nullptr;
    const uint8_t* dc = nullptr;
};

struct GpuBlockDesc
{
    uint32_t dc_base = 0;
    uint32_t ac_meta_base = 0;
    uint64_t output_base = 0;
    uint16_t block_x = 0;
    uint16_t block_y = 0;
    uint16_t width = 0;
    uint16_t height = 0;
};

struct ChunkDecodeWork
{
    int frame_index = 0;
    int chunk_y = 0;
    int chunk_height = 0;
    int blocks_x = 0;
    int blocks_y = 0;
    uint64_t output_base = 0;
    uint32_t component_blocks = 0;
    std::vector<uint8_t> packed;
    std::vector<uint16_t> dc;
    std::vector<uint16_t> ac;
    std::vector<uint32_t> ac_offsets;
    std::vector<uint32_t> ac_counts;
    bool ok = true;
};

__constant__ float kIdctCos[64];

__device__ __forceinline__ uint16_t bswap16(uint16_t value)
{
    return static_cast<uint16_t>((value >> 8) | (value << 8));
}

__device__ __forceinline__ float half_xdr_bits_to_float(uint16_t bits)
{
    return __half2float(__ushort_as_half(bswap16(bits)));
}

__device__ __forceinline__ uint16_t float_to_half_bits(float value)
{
    return __half_as_ushort(__float2half_rn(value));
}

__device__ __forceinline__ int zig_to_natural(int zig)
{
    constexpr int normal_to_zig[64] = {
        0, 1, 5, 6, 14, 15, 27, 28,
        2, 4, 7, 13, 16, 26, 29, 42,
        3, 8, 12, 17, 25, 30, 41, 43,
        9, 11, 18, 24, 31, 40, 44, 53,
        10, 19, 23, 32, 39, 45, 52, 54,
        20, 22, 33, 38, 46, 51, 55, 60,
        21, 34, 37, 47, 50, 56, 59, 61,
        35, 36, 48, 49, 57, 58, 62, 63
    };
    for (int i = 0; i < 64; ++i)
    {
        if (normal_to_zig[i] == zig)
            return i;
    }
    return 0;
}

__device__ float idct_pixel(const float* coeff, int x, int y)
{
    float sum = 0.0f;
    for (int v = 0; v < 8; ++v)
    {
        const float cv = (v == 0) ? 0.70710678118f : 1.0f;
        const float cosy = kIdctCos[v * 8 + y];
        for (int u = 0; u < 8; ++u)
        {
            const float cu = (u == 0) ? 0.70710678118f : 1.0f;
            sum += cu * cv * coeff[v * 8 + u] * kIdctCos[u * 8 + x] * cosy;
        }
    }
    return sum * 0.25f;
}

__global__ void DwaCoeffReconstructKernel(
    const GpuBlockDesc* blocks,
    uint32_t block_count,
    const uint16_t* dc_values,
    const uint16_t* ac_values,
    const uint32_t* ac_offsets,
    const uint32_t* ac_counts,
    ushort4* output)
{
    const uint32_t block_index = blockIdx.x;
    const int tid = threadIdx.x;
    if (block_index >= block_count || tid >= 64)
        return;

    __shared__ float coeff[3][64];

    for (int comp = 0; comp < 3; ++comp)
        coeff[comp][tid] = 0.0f;
    __syncthreads();

    if (tid < 3)
    {
        const GpuBlockDesc desc = blocks[block_index];
        const uint32_t plane_blocks = static_cast<uint32_t>(((desc.width + 7) / 8) * ((desc.height + 7) / 8));
        const uint32_t local_block = static_cast<uint32_t>(desc.block_y) * ((desc.width + 7) / 8u) + static_cast<uint32_t>(desc.block_x);
        const uint32_t dc_index = desc.dc_base + static_cast<uint32_t>(tid) * plane_blocks + local_block;
        coeff[tid][0] = half_xdr_bits_to_float(dc_values[dc_index]);

        const uint32_t meta_index = desc.ac_meta_base + local_block * 3u + static_cast<uint32_t>(tid);
        const uint32_t ac_offset = ac_offsets[meta_index];
        const uint32_t ac_count = ac_counts[meta_index];
        int dct_comp = 1;
        for (uint32_t i = 0; i < ac_count && dct_comp < 64; ++i)
        {
            const uint16_t value = ac_values[ac_offset + i];
            if ((value & 0xff00u) == 0xff00u)
            {
                const int run = value & 0xffu;
                dct_comp += (run == 0) ? 64 : run;
            }
            else
            {
                coeff[tid][zig_to_natural(dct_comp)] = half_xdr_bits_to_float(value);
                ++dct_comp;
            }
        }
    }
    __syncthreads();

    const GpuBlockDesc desc = blocks[block_index];
    const int px = static_cast<int>(desc.block_x) * 8 + (tid & 7);
    const int py = static_cast<int>(desc.block_y) * 8 + (tid >> 3);
    if (px >= desc.width || py >= desc.height)
        return;

    const int x = tid & 7;
    const int y = tid >> 3;
    const float yc = idct_pixel(coeff[0], x, y);
    const float cb = idct_pixel(coeff[1], x, y);
    const float cr = idct_pixel(coeff[2], x, y);

    const float r = yc + 1.5747f * cr;
    const float g = yc - 0.1873f * cb - 0.4682f * cr;
    const float b = yc + 1.8556f * cb;
    output[desc.output_base + static_cast<uint64_t>(py) * desc.width + static_cast<uint64_t>(px)] =
        make_ushort4(float_to_half_bits(r), float_to_half_bits(g), float_to_half_bits(b), float_to_half_bits(1.0f));
}

Options ParseArgs(int argc, wchar_t** argv)
{
    Options opts;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--limit" && i + 1 < argc)
            opts.limit = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--passes" && i + 1 < argc)
            opts.passes = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--workers" && i + 1 < argc)
            opts.workers = std::max(1, _wtoi(argv[++i]));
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

    out.ac = data + offset + static_cast<size_t>(unknown_size);
    out.dc = out.ac + static_cast<size_t>(ac_size);
    return true;
}

bool ParseDwaSections(const uint8_t* data, size_t size, DwaChunkSections& out)
{
    if (ParseDwaSectionsAt(data, size, out))
        return true;
    if (size > 8)
        return ParseDwaSectionsAt(data + 8, size - 8, out);
    return false;
}

void CheckCuda(cudaError_t rc, const char* label)
{
    if (rc != cudaSuccess)
    {
        std::cerr << label << " failed: " << cudaGetErrorString(rc) << "\n";
        std::exit(3);
    }
}

bool DecompressAc(
    const uint8_t* compressed,
    size_t compressed_size,
    uint64_t output_count,
    std::vector<uint16_t>& out,
    std::vector<uint8_t>& spare)
{
    out.resize(static_cast<size_t>(output_count));
    const uint64_t spare_bytes = internal_exr_huf_decompress_spare_bytes();
    if (spare.size() != spare_bytes)
        spare.resize(static_cast<size_t>(spare_bytes));

    const exr_result_t rv = internal_huf_decompress(
        nullptr,
        compressed,
        static_cast<uint64_t>(compressed_size),
        out.data(),
        output_count,
        spare.data(),
        spare_bytes);
    if (rv != EXR_ERR_SUCCESS)
    {
        std::wcerr << L"internal_huf_decompress failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
        return false;
    }
    return true;
}

bool DecompressDc(
    const uint8_t* compressed,
    size_t compressed_size,
    uint64_t output_count,
    libdeflate_decompressor* decompressor,
    std::vector<uint16_t>& out)
{
    out.resize(static_cast<size_t>(output_count));
    size_t actual_in = 0;
    size_t actual_out = 0;
    const libdeflate_result res = libdeflate_zlib_decompress_ex(
        decompressor,
        compressed,
        compressed_size,
        out.data(),
        out.size() * sizeof(uint16_t),
        &actual_in,
        &actual_out);
    if (res != LIBDEFLATE_SUCCESS || actual_in != compressed_size)
    {
        std::wcerr << L"libdeflate_zlib_decompress_ex failed: " << static_cast<int>(res) << L"\n";
        return false;
    }
    return true;
}

bool BuildAcMeta(
    const std::vector<uint16_t>& ac,
    uint32_t ac_base,
    uint32_t component_block_count,
    std::vector<uint32_t>& offsets,
    std::vector<uint32_t>& counts)
{
    uint32_t cursor = 0;
    for (uint32_t block = 0; block < component_block_count; ++block)
    {
        const uint32_t start = cursor;
        int dct_comp = 1;
        while (dct_comp < 64)
        {
            if (cursor >= ac.size())
                return false;
            const uint16_t value = ac[cursor++];
            if ((value & 0xff00u) == 0xff00u)
            {
                const int run = value & 0xffu;
                dct_comp += (run == 0) ? 64 : run;
            }
            else
            {
                ++dct_comp;
            }
        }
        offsets.push_back(ac_base + start);
        counts.push_back(cursor - start);
    }
    return true;
}

bool DecodeChunkPayload(ChunkDecodeWork& work)
{
    DwaChunkSections sections;
    if (!ParseDwaSections(work.packed.data(), work.packed.size(), sections))
    {
        work.ok = false;
        return false;
    }

    std::vector<uint8_t> huf_spare;
    libdeflate_decompressor* dc_decompressor = libdeflate_alloc_decompressor();
    if (!dc_decompressor)
    {
        work.ok = false;
        return false;
    }

    const bool ok =
        DecompressAc(
            sections.ac,
            static_cast<size_t>(sections.counters[AC_COMPRESSED_SIZE]),
            sections.counters[AC_UNCOMPRESSED_COUNT],
            work.ac,
            huf_spare) &&
        DecompressDc(
            sections.dc,
            static_cast<size_t>(sections.counters[DC_COMPRESSED_SIZE]),
            sections.counters[DC_UNCOMPRESSED_COUNT],
            dc_decompressor,
            work.dc) &&
        work.dc.size() >= work.component_blocks &&
        BuildAcMeta(work.ac, 0, work.component_blocks, work.ac_offsets, work.ac_counts);

    libdeflate_free_decompressor(dc_decompressor);
    work.ok = ok;
    return ok;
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

    const int frame_count = std::min<int>(std::max(1, opts.limit), static_cast<int>(probe.files.size()));
    std::vector<uint16_t> all_dc;
    std::vector<uint16_t> all_ac;
    std::vector<uint32_t> ac_offsets;
    std::vector<uint32_t> ac_counts;
    std::vector<GpuBlockDesc> blocks;

    double read_ms = 0.0;
    double entropy_ms = 0.0;
    double pack_ms = 0.0;
    std::vector<ChunkDecodeWork> chunk_work;
    const auto load_started = std::chrono::high_resolution_clock::now();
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

        const int width = dw.max.x - dw.min.x + 1;
        const int full_height = dw.max.y - dw.min.y + 1;
        const uint64_t output_base =
            static_cast<uint64_t>(frame_index) * static_cast<uint64_t>(width) * static_cast<uint64_t>(full_height);
        chunk_work.reserve(chunk_work.size() + static_cast<size_t>(chunk_count));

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

            ChunkDecodeWork work;
            work.frame_index = frame_index;
            work.chunk_y = cinfo.start_y - dw.min.y;
            work.chunk_height = std::min(scanlines_per_chunk, full_height - work.chunk_y);
            work.blocks_x = (width + 7) / 8;
            work.blocks_y = (work.chunk_height + 7) / 8;
            work.output_base = output_base;
            work.component_blocks = static_cast<uint32_t>(work.blocks_x * work.blocks_y) * 3u;
            work.packed.resize(static_cast<size_t>(cinfo.packed_size));
            const auto read_started = std::chrono::high_resolution_clock::now();
            rv = exr_read_chunk(ctxt, 0, &cinfo, work.packed.data());
            const auto read_ended = std::chrono::high_resolution_clock::now();
            read_ms += std::chrono::duration<double, std::milli>(read_ended - read_started).count();
            if (rv != EXR_ERR_SUCCESS)
            {
                std::wcerr << L"chunk read failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
                exr_finish(&ctxt);
                return 7;
            }

            chunk_work.emplace_back(std::move(work));
        }

        exr_finish(&ctxt);
    }

    const int decode_workers = opts.workers > 0
        ? opts.workers
        : std::max(1u, std::thread::hardware_concurrency());
    const auto entropy_started = std::chrono::high_resolution_clock::now();
    std::atomic<int> next_chunk { 0 };
    std::vector<std::thread> decode_threads;
    decode_threads.reserve(static_cast<size_t>(decode_workers));
    for (int worker = 0; worker < decode_workers; ++worker)
    {
        decode_threads.emplace_back([&] {
            for (;;)
            {
                const int index = next_chunk.fetch_add(1, std::memory_order_relaxed);
                if (index >= static_cast<int>(chunk_work.size()))
                    break;
                DecodeChunkPayload(chunk_work[static_cast<size_t>(index)]);
            }
        });
    }
    for (auto& thread : decode_threads)
        thread.join();
    const auto entropy_ended = std::chrono::high_resolution_clock::now();
    entropy_ms = std::chrono::duration<double, std::milli>(entropy_ended - entropy_started).count();

    const auto pack_started = std::chrono::high_resolution_clock::now();
    size_t total_ac_values = 0;
    size_t total_dc_values = 0;
    size_t total_meta_values = 0;
    size_t total_blocks = 0;
    for (const ChunkDecodeWork& work : chunk_work)
    {
        if (!work.ok)
        {
            std::wcerr << L"Chunk decode failed at frame " << work.frame_index
                << L" y " << work.chunk_y << L"\n";
            return 9;
        }
        total_ac_values += work.ac.size();
        total_dc_values += work.component_blocks;
        total_meta_values += work.ac_offsets.size();
        total_blocks += static_cast<size_t>(work.blocks_x) * static_cast<size_t>(work.blocks_y);
    }
    all_ac.reserve(total_ac_values);
    all_dc.reserve(total_dc_values);
    ac_offsets.reserve(total_meta_values);
    ac_counts.reserve(total_meta_values);
    blocks.reserve(total_blocks);

    for (const ChunkDecodeWork& work : chunk_work)
    {
        const uint32_t dc_base = static_cast<uint32_t>(all_dc.size());
        const uint32_t ac_base = static_cast<uint32_t>(all_ac.size());
        const uint32_t meta_base = static_cast<uint32_t>(ac_offsets.size());
        all_dc.insert(all_dc.end(), work.dc.begin(), work.dc.begin() + work.component_blocks);
        all_ac.insert(all_ac.end(), work.ac.begin(), work.ac.end());
        ac_offsets.resize(ac_offsets.size() + work.ac_offsets.size());
        ac_counts.resize(ac_counts.size() + work.ac_counts.size());
        for (size_t i = 0; i < work.ac_offsets.size(); ++i)
        {
            ac_offsets[static_cast<size_t>(meta_base) + i] = ac_base + work.ac_offsets[i];
            ac_counts[static_cast<size_t>(meta_base) + i] = work.ac_counts[i];
        }

        for (int by = 0; by < work.blocks_y; ++by)
        {
            for (int bx = 0; bx < work.blocks_x; ++bx)
            {
                GpuBlockDesc desc;
                desc.dc_base = dc_base;
                desc.ac_meta_base = meta_base;
                desc.output_base = work.output_base + static_cast<uint64_t>(work.chunk_y) * static_cast<uint64_t>(probe.first_frame.width);
                desc.block_x = static_cast<uint16_t>(bx);
                desc.block_y = static_cast<uint16_t>(by);
                desc.width = static_cast<uint16_t>(probe.first_frame.width);
                desc.height = static_cast<uint16_t>(work.chunk_height);
                blocks.push_back(desc);
            }
        }
    }
    const auto pack_ended = std::chrono::high_resolution_clock::now();
    pack_ms = std::chrono::duration<double, std::milli>(pack_ended - pack_started).count();
    const auto load_ended = std::chrono::high_resolution_clock::now();
    const double load_ms = std::chrono::duration<double, std::milli>(load_ended - load_started).count();

    int cuda_device_count = 0;
    CheckCuda(cudaGetDeviceCount(&cuda_device_count), "cudaGetDeviceCount");
    if (cuda_device_count <= 0)
    {
        std::cerr << "No CUDA devices available.\n";
        return 12;
    }
    CheckCuda(cudaSetDevice(0), "cudaSetDevice");

    float host_cos[64] {};
    constexpr float pi = 3.14159265358979323846f;
    for (int u = 0; u < 8; ++u)
        for (int x = 0; x < 8; ++x)
            host_cos[u * 8 + x] = std::cos(((2.0f * static_cast<float>(x) + 1.0f) * static_cast<float>(u) * pi) / 16.0f);
    CheckCuda(cudaMemcpyToSymbol(kIdctCos, host_cos, sizeof(host_cos)), "cudaMemcpyToSymbol(kIdctCos)");

    GpuBlockDesc* device_blocks = nullptr;
    uint16_t* device_dc = nullptr;
    uint16_t* device_ac = nullptr;
    uint32_t* device_ac_offsets = nullptr;
    uint32_t* device_ac_counts = nullptr;
    ushort4* device_output = nullptr;
    const size_t output_pixels =
        static_cast<size_t>(frame_count) *
        static_cast<size_t>(probe.first_frame.width) *
        static_cast<size_t>(probe.first_frame.height);

    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_blocks), blocks.size() * sizeof(GpuBlockDesc)), "cudaMalloc blocks");
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_dc), all_dc.size() * sizeof(uint16_t)), "cudaMalloc dc");
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_ac), all_ac.size() * sizeof(uint16_t)), "cudaMalloc ac");
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_ac_offsets), ac_offsets.size() * sizeof(uint32_t)), "cudaMalloc ac offsets");
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_ac_counts), ac_counts.size() * sizeof(uint32_t)), "cudaMalloc ac counts");
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_output), output_pixels * sizeof(ushort4)), "cudaMalloc output");
    CheckCuda(cudaMemcpy(device_blocks, blocks.data(), blocks.size() * sizeof(GpuBlockDesc), cudaMemcpyHostToDevice), "cudaMemcpy blocks");
    CheckCuda(cudaMemcpy(device_dc, all_dc.data(), all_dc.size() * sizeof(uint16_t), cudaMemcpyHostToDevice), "cudaMemcpy dc");
    CheckCuda(cudaMemcpy(device_ac, all_ac.data(), all_ac.size() * sizeof(uint16_t), cudaMemcpyHostToDevice), "cudaMemcpy ac");
    CheckCuda(cudaMemcpy(device_ac_offsets, ac_offsets.data(), ac_offsets.size() * sizeof(uint32_t), cudaMemcpyHostToDevice), "cudaMemcpy ac offsets");
    CheckCuda(cudaMemcpy(device_ac_counts, ac_counts.data(), ac_counts.size() * sizeof(uint32_t), cudaMemcpyHostToDevice), "cudaMemcpy ac counts");

    cudaEvent_t start {};
    cudaEvent_t stop {};
    CheckCuda(cudaEventCreate(&start), "cudaEventCreate start");
    CheckCuda(cudaEventCreate(&stop), "cudaEventCreate stop");

    float kernel_ms_total = 0.0f;
    for (int pass = 0; pass < opts.passes; ++pass)
    {
        CheckCuda(cudaEventRecord(start), "cudaEventRecord start");
        DwaCoeffReconstructKernel<<<static_cast<unsigned int>(blocks.size()), 64>>>(
            device_blocks,
            static_cast<uint32_t>(blocks.size()),
            device_dc,
            device_ac,
            device_ac_offsets,
            device_ac_counts,
            device_output);
        CheckCuda(cudaGetLastError(), "DwaCoeffReconstructKernel");
        CheckCuda(cudaEventRecord(stop), "cudaEventRecord stop");
        CheckCuda(cudaEventSynchronize(stop), "cudaEventSynchronize stop");
        float elapsed = 0.0f;
        CheckCuda(cudaEventElapsedTime(&elapsed, start, stop), "cudaEventElapsedTime");
        kernel_ms_total += elapsed;
    }

    std::vector<ushort4> sample(16);
    CheckCuda(cudaMemcpy(sample.data(), device_output, sample.size() * sizeof(ushort4), cudaMemcpyDeviceToHost), "cudaMemcpy output sample");
    uint64_t checksum = 0;
    for (const auto& value : sample)
        checksum += value.x + value.y + value.z + value.w;

    const double avg_kernel_ms = static_cast<double>(kernel_ms_total) / static_cast<double>(opts.passes);
    std::wcout << L"CUDA DWAB coefficient reconstruction bench\n";
    std::wcout << L"Frames: " << frame_count << L"/" << probe.files.size()
        << L"  size " << probe.first_frame.width << L"x" << probe.first_frame.height
        << L"  workers " << decode_workers
        << L"  blocks " << blocks.size()
        << L"  DC MB " << std::fixed << std::setprecision(2) << (static_cast<double>(all_dc.size() * sizeof(uint16_t)) / (1024.0 * 1024.0))
        << L"  AC MB " << (static_cast<double>(all_ac.size() * sizeof(uint16_t)) / (1024.0 * 1024.0)) << L"\n";
    std::wcout << L"Load/prep " << load_ms << L" ms"
        << L"  read " << read_ms << L" ms"
        << L"  entropy " << entropy_ms << L" ms"
        << L"  pack " << pack_ms << L" ms"
        << L"  throughput " << (static_cast<double>(frame_count) * 1000.0 / std::max(1.0, load_ms)) << L" fps\n";
    std::wcout << L"CUDA reconstruct avg " << std::fixed << std::setprecision(3)
        << avg_kernel_ms << L" ms"
        << L"  equivalent " << (static_cast<double>(frame_count) * 1000.0 / std::max(0.001, avg_kernel_ms))
        << L" fps"
        << L"  checksum " << checksum << L"\n";

    cudaEventDestroy(start);
    cudaEventDestroy(stop);
    cudaFree(device_output);
    cudaFree(device_ac_counts);
    cudaFree(device_ac_offsets);
    cudaFree(device_ac);
    cudaFree(device_dc);
    cudaFree(device_blocks);
    return 0;
}
