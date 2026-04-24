#include "sequence_probe.h"

#include <OpenEXR/openexr_context.h>
#include <OpenEXR/openexr_attr.h>
#include <OpenEXR/openexr_chunkio.h>
#include <OpenEXR/openexr_part.h>
#include <OpenEXR/openexr_errors.h>

#include <cuda_runtime.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace
{
struct Options
{
    std::filesystem::path folder = L"E:\\ExrPlayer\\TestFootage\\Front";
    int limit = 0;
};

__global__ void TouchPackedChunkKernel(const uint8_t* data, size_t size, uint64_t* checksum)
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

void CheckCuda(cudaError_t rc, const char* label)
{
    if (rc != cudaSuccess)
    {
        std::cerr << label << " failed: " << cudaGetErrorString(rc) << "\n";
        std::exit(3);
    }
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

    uint8_t* pinned = nullptr;
    uint8_t* device_chunk = nullptr;
    uint64_t* device_checksum = nullptr;
    size_t pinned_size = 0;
    size_t device_size = 0;
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_checksum), sizeof(uint64_t)), "cudaMalloc checksum");
    CheckCuda(cudaMemset(device_checksum, 0, sizeof(uint64_t)), "cudaMemset checksum");

    uint64_t total_packed_bytes = 0;
    uint64_t total_chunks = 0;
    double read_ms = 0.0;
    double h2d_ms = 0.0;
    double kernel_ms = 0.0;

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
                if (pinned) cudaFreeHost(pinned);
                pinned_size = packed_size;
                CheckCuda(cudaHostAlloc(reinterpret_cast<void**>(&pinned), pinned_size, cudaHostAllocDefault), "cudaHostAlloc");
            }
            if (packed_size > device_size)
            {
                if (device_chunk) cudaFree(device_chunk);
                device_size = packed_size;
                CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_chunk), device_size), "cudaMalloc chunk");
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

            cudaEvent_t copy_start {};
            cudaEvent_t copy_end {};
            CheckCuda(cudaEventCreate(&copy_start), "cudaEventCreate");
            CheckCuda(cudaEventCreate(&copy_end), "cudaEventCreate");
            CheckCuda(cudaEventRecord(copy_start), "cudaEventRecord copy start");
            CheckCuda(cudaMemcpy(device_chunk, pinned, packed_size, cudaMemcpyHostToDevice), "cudaMemcpy H2D");
            CheckCuda(cudaEventRecord(copy_end), "cudaEventRecord copy end");
            CheckCuda(cudaEventSynchronize(copy_end), "cudaEventSynchronize copy");
            float copy_elapsed = 0.0f;
            CheckCuda(cudaEventElapsedTime(&copy_elapsed, copy_start, copy_end), "cudaEventElapsedTime copy");
            h2d_ms += copy_elapsed;
            cudaEventDestroy(copy_start);
            cudaEventDestroy(copy_end);

            cudaEvent_t kernel_start {};
            cudaEvent_t kernel_end {};
            CheckCuda(cudaEventCreate(&kernel_start), "cudaEventCreate kernel");
            CheckCuda(cudaEventCreate(&kernel_end), "cudaEventCreate kernel");
            CheckCuda(cudaEventRecord(kernel_start), "cudaEventRecord kernel start");
            TouchPackedChunkKernel<<<256, 256>>>(device_chunk, packed_size, device_checksum);
            CheckCuda(cudaGetLastError(), "TouchPackedChunkKernel");
            CheckCuda(cudaEventRecord(kernel_end), "cudaEventRecord kernel end");
            CheckCuda(cudaEventSynchronize(kernel_end), "cudaEventSynchronize kernel");
            float kernel_elapsed = 0.0f;
            CheckCuda(cudaEventElapsedTime(&kernel_elapsed, kernel_start, kernel_end), "cudaEventElapsedTime kernel");
            kernel_ms += kernel_elapsed;
            cudaEventDestroy(kernel_start);
            cudaEventDestroy(kernel_end);

            total_packed_bytes += packed_size;
            ++total_chunks;
        }

        exr_finish(&ctxt);
    }

    uint64_t checksum = 0;
    CheckCuda(cudaMemcpy(&checksum, device_checksum, sizeof(uint64_t), cudaMemcpyDeviceToHost), "cudaMemcpy checksum");
    const auto total_ended = std::chrono::high_resolution_clock::now();
    const double total_ms = std::chrono::duration<double, std::milli>(total_ended - total_started).count();

    std::wcout << L"DWAB CUDA packed-chunk bench\n";
    std::wcout << L"Frames: " << frame_count << L"/" << probe.files.size()
        << L"  Chunks: " << total_chunks
        << L"  Packed MB: " << std::fixed << std::setprecision(2)
        << (static_cast<double>(total_packed_bytes) / (1024.0 * 1024.0)) << L"\n";
    std::wcout << L"Total: " << total_ms << L" ms, "
        << (static_cast<double>(frame_count) * 1000.0 / std::max(1.0, total_ms))
        << L" frames/sec container+upload\n";
    std::wcout << L"Chunk read ms: " << read_ms
        << L"  H2D ms: " << h2d_ms
        << L"  kernel-touch ms: " << kernel_ms
        << L"  checksum: " << checksum << L"\n";

    if (device_checksum) cudaFree(device_checksum);
    if (device_chunk) cudaFree(device_chunk);
    if (pinned) cudaFreeHost(pinned);
    return 0;
}
