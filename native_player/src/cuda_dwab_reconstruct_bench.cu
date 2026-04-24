#include <cuda_fp16.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>

namespace
{
struct Options
{
    int width = 4156;
    int height = 2592;
    int frames = 670;
    int resident_slots = 72;
    int passes = 4;
};

__global__ void SyntheticDwaBlockReconstructKernel(
    const __half* dc_values,
    ushort4* output,
    int width,
    int height,
    int blocks_x,
    int blocks_y,
    int frame_count,
    int resident_slots)
{
    const int block_index = blockIdx.x;
    const int pixel_index = threadIdx.x;
    const int blocks_per_frame = blocks_x * blocks_y;
    const int total_blocks = blocks_per_frame * frame_count;
    if (block_index >= total_blocks || pixel_index >= 64)
        return;

    const int frame = block_index / blocks_per_frame;
    const int local_block = block_index - frame * blocks_per_frame;
    const int block_y = local_block / blocks_x;
    const int block_x = local_block - block_y * blocks_x;
    const int px = block_x * 8 + (pixel_index & 7);
    const int py = block_y * 8 + (pixel_index >> 3);
    if (px >= width || py >= height)
        return;

    const __half yv = dc_values[block_index * 3 + 0];
    const __half cb = dc_values[block_index * 3 + 1];
    const __half cr = dc_values[block_index * 3 + 2];

    const float y = __half2float(yv);
    const float b = __half2float(cb);
    const float r = __half2float(cr);
    const float out_r = y + 1.5747f * r;
    const float out_g = y - 0.1873f * b - 0.4682f * r;
    const float out_b = y + 1.8556f * b;

    const int slot = frame % resident_slots;
    const size_t pixel_offset =
        (static_cast<size_t>(slot) * static_cast<size_t>(width) * static_cast<size_t>(height)) +
        (static_cast<size_t>(py) * static_cast<size_t>(width)) +
        static_cast<size_t>(px);
    output[pixel_offset] = make_ushort4(
        __half_as_ushort(__float2half_rn(out_r)),
        __half_as_ushort(__float2half_rn(out_g)),
        __half_as_ushort(__float2half_rn(out_b)),
        __half_as_ushort(__float2half_rn(1.0f)));
}

Options ParseArgs(int argc, char** argv)
{
    Options opts;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--width" && i + 1 < argc)
            opts.width = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--height" && i + 1 < argc)
            opts.height = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--frames" && i + 1 < argc)
            opts.frames = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--resident" && i + 1 < argc)
            opts.resident_slots = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--passes" && i + 1 < argc)
            opts.passes = std::max(1, std::atoi(argv[++i]));
    }
    return opts;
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

int main(int argc, char** argv)
{
    const Options opts = ParseArgs(argc, argv);
    int device_count = 0;
    CheckCuda(cudaGetDeviceCount(&device_count), "cudaGetDeviceCount");
    if (device_count <= 0)
    {
        std::cerr << "No CUDA devices available.\n";
        return 3;
    }
    CheckCuda(cudaSetDevice(0), "cudaSetDevice");

    const int blocks_x = (opts.width + 7) / 8;
    const int blocks_y = (opts.height + 7) / 8;
    const int blocks_per_frame = blocks_x * blocks_y;
    const int total_blocks = blocks_per_frame * opts.frames;
    const size_t dc_count = static_cast<size_t>(total_blocks) * 3u;
    const size_t pixel_count =
        static_cast<size_t>(opts.width) * static_cast<size_t>(opts.height) *
        static_cast<size_t>(std::min(opts.resident_slots, opts.frames));

    __half* device_dc = nullptr;
    ushort4* device_output = nullptr;
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_dc), dc_count * sizeof(__half)), "cudaMalloc dc");
    CheckCuda(cudaMalloc(reinterpret_cast<void**>(&device_output), pixel_count * sizeof(ushort4)), "cudaMalloc output");
    CheckCuda(cudaMemset(device_dc, 0x20, dc_count * sizeof(__half)), "cudaMemset dc");

    cudaEvent_t start {};
    cudaEvent_t stop {};
    CheckCuda(cudaEventCreate(&start), "cudaEventCreate");
    CheckCuda(cudaEventCreate(&stop), "cudaEventCreate");

    float total_kernel_ms = 0.0f;
    for (int pass = 0; pass < opts.passes; ++pass)
    {
        CheckCuda(cudaEventRecord(start), "cudaEventRecord start");
        SyntheticDwaBlockReconstructKernel<<<total_blocks, 64>>>(
            device_dc,
            device_output,
            opts.width,
            opts.height,
            blocks_x,
            blocks_y,
            opts.frames,
            std::min(opts.resident_slots, opts.frames));
        CheckCuda(cudaGetLastError(), "SyntheticDwaBlockReconstructKernel");
        CheckCuda(cudaEventRecord(stop), "cudaEventRecord stop");
        CheckCuda(cudaEventSynchronize(stop), "cudaEventSynchronize stop");
        float elapsed = 0.0f;
        CheckCuda(cudaEventElapsedTime(&elapsed, start, stop), "cudaEventElapsedTime");
        total_kernel_ms += elapsed;
    }

    const double avg_ms = static_cast<double>(total_kernel_ms) / static_cast<double>(opts.passes);
    std::cout << "CUDA DWAB synthetic block reconstruction\n";
    std::cout << "Frames: " << opts.frames
        << " resident slots: " << std::min(opts.resident_slots, opts.frames)
        << " size: " << opts.width << "x" << opts.height
        << " blocks/frame: " << blocks_per_frame
        << " total blocks: " << total_blocks << "\n";
    std::cout << std::fixed << std::setprecision(2)
        << "Resident output: " << (static_cast<double>(pixel_count * sizeof(ushort4)) / (1024.0 * 1024.0 * 1024.0))
        << " GiB\n";
    std::cout << std::fixed << std::setprecision(3)
        << "Avg kernel: " << avg_ms << " ms"
        << "  throughput: " << (static_cast<double>(opts.frames) * 1000.0 / std::max(0.001, avg_ms))
        << " frames/sec synthetic\n";

    cudaEventDestroy(start);
    cudaEventDestroy(stop);
    cudaFree(device_output);
    cudaFree(device_dc);
    return 0;
}
