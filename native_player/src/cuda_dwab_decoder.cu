#include "cuda_dwab_decoder.h"

#include <OpenEXR/openexr_attr.h>
#include <OpenEXR/openexr_chunkio.h>
#include <OpenEXR/openexr_context.h>
#include <OpenEXR/openexr_errors.h>
#include <OpenEXR/openexr_part.h>
#include <Imath/half.h>

extern "C" {
#include "internal_huf.h"
}

#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <libdeflate.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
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

struct DeviceBuffer
{
    void* ptr = nullptr;
    size_t bytes = 0;

    ~DeviceBuffer()
    {
        if (ptr) cudaFree(ptr);
    }
};

struct ThreadCudaState
{
    bool initialized = false;
    cudaStream_t stream = nullptr;
    DeviceBuffer blocks;
    DeviceBuffer dc;
    DeviceBuffer ac;
    DeviceBuffer ac_offsets;
    DeviceBuffer ac_counts;
    DeviceBuffer output;
    DeviceBuffer linear_lut;
    bool linear_lut_uploaded = false;

    ~ThreadCudaState()
    {
        if (stream) cudaStreamDestroy(stream);
    }
};

struct DwaStageTimes
{
    double open_ms = 0.0;
    double read_ms = 0.0;
    double ac_ms = 0.0;
    double dc_ms = 0.0;
    double meta_ms = 0.0;
    double host_pack_ms = 0.0;
    double upload_ms = 0.0;
    double kernel_ms = 0.0;
    double download_ms = 0.0;
};

using Clock = std::chrono::high_resolution_clock;

double MsSince(Clock::time_point started)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - started).count();
}

std::wstring Widen(const char* text)
{
    if (!text) return L"";
    return std::wstring(text, text + std::strlen(text));
}

bool CheckCuda(cudaError_t rc, std::wstring& error, const wchar_t* label)
{
    if (rc == cudaSuccess) return true;
    error = std::wstring(label) + L": " + Widen(cudaGetErrorString(rc));
    return false;
}

bool EnsureDeviceBuffer(DeviceBuffer& buffer, size_t bytes, std::wstring& error)
{
    if (bytes == 0) return true;
    if (buffer.bytes >= bytes)
        return true;
    if (buffer.ptr)
    {
        cudaFree(buffer.ptr);
        buffer.ptr = nullptr;
        buffer.bytes = 0;
    }
    if (!CheckCuda(cudaMalloc(&buffer.ptr, bytes), error, L"cudaMalloc"))
        return false;
    buffer.bytes = bytes;
    return true;
}

bool EnsureThreadCuda(ThreadCudaState& state, std::wstring& error)
{
    if (state.initialized)
        return true;

    int device_count = 0;
    if (!CheckCuda(cudaGetDeviceCount(&device_count), error, L"cudaGetDeviceCount"))
        return false;
    if (device_count <= 0)
    {
        error = L"No CUDA device available.";
        return false;
    }
    if (!CheckCuda(cudaSetDevice(0), error, L"cudaSetDevice"))
        return false;
    if (!CheckCuda(cudaStreamCreateWithFlags(&state.stream, cudaStreamNonBlocking), error, L"cudaStreamCreateWithFlags"))
        return false;

    state.initialized = true;
    return true;
}

float HostHalfToFloat(uint16_t bits);

uint16_t HostFloatToHalfBits(float value)
{
    Imath::half half_value(value);
    return half_value.bits();
}

std::vector<uint16_t> BuildDwaLinearLut()
{
    std::vector<uint16_t> lut(65536);
    for (uint32_t bits = 0; bits < lut.size(); ++bits)
    {
        if (bits == 0 || (bits & 0x7c00u) == 0x7c00u)
        {
            lut[bits] = 0;
            continue;
        }

        float value = HostHalfToFloat(static_cast<uint16_t>(bits));
        const float sign = value < 0.0f ? -1.0f : 1.0f;
        value = std::fabs(value);

        float linear = 0.0f;
        if (value <= 1.0f)
            linear = std::pow(value, 2.2f);
        else
            linear = std::pow(9.02501329156f, value - 1.0f);
        lut[bits] = HostFloatToHalfBits(sign * linear);
    }
    return lut;
}

bool EnsureDwaLinearLut(ThreadCudaState& state, std::wstring& error)
{
    if (state.linear_lut_uploaded)
        return true;

    const std::vector<uint16_t> lut = BuildDwaLinearLut();
    const size_t bytes = lut.size() * sizeof(uint16_t);
    if (!EnsureDeviceBuffer(state.linear_lut, bytes, error))
        return false;
    if (!CheckCuda(cudaMemcpyAsync(state.linear_lut.ptr, lut.data(), bytes, cudaMemcpyHostToDevice, state.stream), error, L"cudaMemcpyAsync dwa linear lut") ||
        !CheckCuda(cudaStreamSynchronize(state.stream), error, L"cudaStreamSynchronize dwa linear lut"))
    {
        return false;
    }
    state.linear_lut_uploaded = true;
    return true;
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

bool DecompressAc(
    const uint8_t* compressed,
    size_t compressed_size,
    uint64_t output_count,
    std::vector<uint16_t>& out,
    std::vector<uint8_t>& spare,
    std::wstring& error)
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
        error = L"internal_huf_decompress failed: " + Widen(exr_get_default_error_message(rv));
        return false;
    }
    return true;
}

bool DecompressDc(
    const uint8_t* compressed,
    size_t compressed_size,
    uint64_t output_count,
    libdeflate_decompressor* decompressor,
    std::vector<uint16_t>& out,
    std::wstring& error)
{
    out.resize(static_cast<size_t>(output_count));
    std::vector<uint8_t> scratch(out.size() * sizeof(uint16_t));
    size_t actual_in = 0;
    size_t actual_out = 0;
    const libdeflate_result res = libdeflate_zlib_decompress_ex(
        decompressor,
        compressed,
        compressed_size,
        scratch.data(),
        scratch.size(),
        &actual_in,
        &actual_out);
    if (res != LIBDEFLATE_SUCCESS || actual_in != compressed_size || actual_out != scratch.size())
    {
        error = L"libdeflate_zlib_decompress_ex failed.";
        return false;
    }

    for (size_t i = 1; i < scratch.size(); ++i)
    {
        const int value = static_cast<int>(scratch[i - 1]) + static_cast<int>(scratch[i]) - 128;
        scratch[i] = static_cast<uint8_t>(value);
    }

    const uint8_t* even = scratch.data();
    const uint8_t* odd = scratch.data() + (scratch.size() + 1) / 2;
    uint8_t* dst = reinterpret_cast<uint8_t*>(out.data());
    for (size_t i = 0; i < scratch.size(); ++i)
        dst[i] = (i % 2 == 0) ? *even++ : *odd++;
    return true;
}

bool BuildAcMeta(
    const std::vector<uint16_t>& ac,
    uint32_t ac_base,
    uint32_t component_block_count,
    std::vector<uint32_t>& offsets,
    std::vector<uint32_t>& counts)
{
    const size_t output_base = offsets.size();
    offsets.resize(output_base + component_block_count);
    counts.resize(output_base + component_block_count);
    const uint16_t* values = ac.data();
    const uint16_t* const end = values + ac.size();
    uint32_t cursor = 0;
    for (uint32_t block = 0; block < component_block_count; ++block)
    {
        const uint32_t start = cursor;
        int dct_comp = 1;
        const uint16_t* ptr = values + cursor;
        while (dct_comp < 64 && ptr < end)
        {
            const uint16_t value = *ptr++;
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
        if (dct_comp < 64)
            return false;
        cursor = static_cast<uint32_t>(ptr - values);
        offsets[output_base + block] = ac_base + start;
        counts[output_base + block] = cursor - start;
    }
    return true;
}

float HostHalfToFloat(uint16_t bits)
{
    const uint32_t sign = (bits & 0x8000u) << 16;
    uint32_t exp = (bits >> 10) & 0x1fu;
    uint32_t mant = bits & 0x3ffu;
    uint32_t fbits = 0;

    if (exp == 0)
    {
        if (mant == 0)
        {
            fbits = sign;
        }
        else
        {
            exp = 1;
            while ((mant & 0x400u) == 0)
            {
                mant <<= 1;
                --exp;
            }
            mant &= 0x3ffu;
            fbits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
        }
    }
    else if (exp == 31)
    {
        fbits = sign | 0x7f800000u | (mant << 13);
    }
    else
    {
        fbits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }

    float out = 0.0f;
    std::memcpy(&out, &fbits, sizeof(float));
    return out;
}

void DebugPrintHalfStats(const wchar_t* label, const std::vector<uint16_t>& values, bool ac_rle)
{
    uint64_t non_finite = 0;
    uint64_t rle_markers = 0;
    uint64_t samples = 0;
    float max_abs = 0.0f;
    uint16_t max_bits = 0;
    for (uint16_t bits : values)
    {
        if (ac_rle && (bits & 0xff00u) == 0xff00u)
        {
            ++rle_markers;
            continue;
        }
        const float value = HostHalfToFloat(bits);
        if (!std::isfinite(value))
            ++non_finite;
        const float abs_value = std::fabs(value);
        if (abs_value > max_abs)
        {
            max_abs = abs_value;
            max_bits = bits;
        }
        ++samples;
    }

    std::wcerr << L"CUDA DWAB debug " << label
        << L": values=" << values.size()
        << L" samples=" << samples
        << L" rle=" << rle_markers
        << L" nonfinite=" << non_finite
        << L" maxAbs=" << max_abs
        << L" maxBits=0x" << std::hex << max_bits << std::dec
        << L"\n";
}

__device__ __forceinline__ float half_xdr_bits_to_float(uint16_t bits)
{
    return __half2float(__ushort_as_half(bits));
}

__device__ __forceinline__ uint16_t float_to_half_bits(float value)
{
    return __half_as_ushort(__float2half_rn(value));
}

__device__ __forceinline__ uint16_t dwa_to_linear_bits(uint16_t bits, const uint16_t* linear_lut)
{
    return linear_lut[bits];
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

__device__ void dct_inverse_dc_only(float* data)
{
    const float value = data[0] * 3.535536e-01f * 3.535536e-01f;
    for (int i = 0; i < 64; ++i)
        data[i] = value;
}

__device__ void dct_inverse_openexr(float* data, int zeroed_rows)
{
    const float a = .5f * cosf(3.14159f / 4.0f);
    const float b = .5f * cosf(3.14159f / 16.0f);
    const float c = .5f * cosf(3.14159f / 8.0f);
    const float d = .5f * cosf(3.f * 3.14159f / 16.0f);
    const float e = .5f * cosf(5.f * 3.14159f / 16.0f);
    const float f = .5f * cosf(3.f * 3.14159f / 8.0f);
    const float g = .5f * cosf(7.f * 3.14159f / 16.0f);

    float alpha[4], beta[4], theta[4], gamma[4];

    for (int row = 0; row < 8 - zeroed_rows; ++row)
    {
        float* row_ptr = data + row * 8;

        alpha[0] = c * row_ptr[2];
        alpha[1] = f * row_ptr[2];
        alpha[2] = c * row_ptr[6];
        alpha[3] = f * row_ptr[6];

        beta[0] = b * row_ptr[1] + d * row_ptr[3] + e * row_ptr[5] + g * row_ptr[7];
        beta[1] = d * row_ptr[1] - g * row_ptr[3] - b * row_ptr[5] - e * row_ptr[7];
        beta[2] = e * row_ptr[1] - b * row_ptr[3] + g * row_ptr[5] + d * row_ptr[7];
        beta[3] = g * row_ptr[1] - e * row_ptr[3] + d * row_ptr[5] - b * row_ptr[7];

        theta[0] = a * (row_ptr[0] + row_ptr[4]);
        theta[3] = a * (row_ptr[0] - row_ptr[4]);
        theta[1] = alpha[0] + alpha[3];
        theta[2] = alpha[1] - alpha[2];

        gamma[0] = theta[0] + theta[1];
        gamma[1] = theta[3] + theta[2];
        gamma[2] = theta[3] - theta[2];
        gamma[3] = theta[0] - theta[1];

        row_ptr[0] = gamma[0] + beta[0];
        row_ptr[1] = gamma[1] + beta[1];
        row_ptr[2] = gamma[2] + beta[2];
        row_ptr[3] = gamma[3] + beta[3];
        row_ptr[4] = gamma[3] - beta[3];
        row_ptr[5] = gamma[2] - beta[2];
        row_ptr[6] = gamma[1] - beta[1];
        row_ptr[7] = gamma[0] - beta[0];
    }

    for (int column = 0; column < 8; ++column)
    {
        alpha[0] = c * data[16 + column];
        alpha[1] = f * data[16 + column];
        alpha[2] = c * data[48 + column];
        alpha[3] = f * data[48 + column];

        beta[0] = b * data[8 + column] + d * data[24 + column] +
                  e * data[40 + column] + g * data[56 + column];
        beta[1] = d * data[8 + column] - g * data[24 + column] -
                  b * data[40 + column] - e * data[56 + column];
        beta[2] = e * data[8 + column] - b * data[24 + column] +
                  g * data[40 + column] + d * data[56 + column];
        beta[3] = g * data[8 + column] - e * data[24 + column] +
                  d * data[40 + column] - b * data[56 + column];

        theta[0] = a * (data[column] + data[32 + column]);
        theta[3] = a * (data[column] - data[32 + column]);
        theta[1] = alpha[0] + alpha[3];
        theta[2] = alpha[1] - alpha[2];

        gamma[0] = theta[0] + theta[1];
        gamma[1] = theta[3] + theta[2];
        gamma[2] = theta[3] - theta[2];
        gamma[3] = theta[0] - theta[1];

        data[column]      = gamma[0] + beta[0];
        data[8 + column]  = gamma[1] + beta[1];
        data[16 + column] = gamma[2] + beta[2];
        data[24 + column] = gamma[3] + beta[3];
        data[32 + column] = gamma[3] - beta[3];
        data[40 + column] = gamma[2] - beta[2];
        data[48 + column] = gamma[1] - beta[1];
        data[56 + column] = gamma[0] - beta[0];
    }
}

__device__ int zeroed_rows_for_last_nonzero(int last_nonzero)
{
    if (last_nonzero < 2) return 7;
    if (last_nonzero < 3) return 6;
    if (last_nonzero < 9) return 5;
    if (last_nonzero < 10) return 4;
    if (last_nonzero < 20) return 3;
    if (last_nonzero < 21) return 2;
    if (last_nonzero < 35) return 1;
    return 0;
}

__global__ void DwaCoeffReconstructKernel(
    const GpuBlockDesc* blocks,
    uint32_t block_count,
    const uint16_t* dc_values,
    const uint16_t* ac_values,
    const uint32_t* ac_offsets,
    const uint32_t* ac_counts,
    const uint16_t* linear_lut,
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

    __shared__ int last_nonzero[3];
    if (tid < 3)
    {
        const GpuBlockDesc desc = blocks[block_index];
        const uint32_t blocks_x = (desc.width + 7u) / 8u;
        const uint32_t blocks_y = (desc.height + 7u) / 8u;
        const uint32_t plane_blocks = blocks_x * blocks_y;
        const uint32_t local_block = static_cast<uint32_t>(desc.block_y) * blocks_x + static_cast<uint32_t>(desc.block_x);
        const uint32_t dc_index = desc.dc_base + static_cast<uint32_t>(tid) * plane_blocks + local_block;
        coeff[tid][0] = half_xdr_bits_to_float(dc_values[dc_index]);
        last_nonzero[tid] = 0;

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
                last_nonzero[tid] = dct_comp;
                ++dct_comp;
            }
        }
    }
    __syncthreads();

    if (tid < 3)
    {
        if (last_nonzero[tid] == 0)
            dct_inverse_dc_only(coeff[tid]);
        else
            dct_inverse_openexr(coeff[tid], zeroed_rows_for_last_nonzero(last_nonzero[tid]));
    }
    __syncthreads();

    const GpuBlockDesc desc = blocks[block_index];
    const int px = static_cast<int>(desc.block_x) * 8 + (tid & 7);
    const int py = static_cast<int>(desc.block_y) * 8 + (tid >> 3);
    if (px >= desc.width || py >= desc.height)
        return;

    const float yc = coeff[0][tid];
    const float cb = coeff[1][tid];
    const float cr = coeff[2][tid];

    const float r = yc + 1.5747f * cr;
    const float g = yc - 0.1873f * cb - 0.4682f * cr;
    const float b = yc + 1.8556f * cb;
    output[desc.output_base + static_cast<uint64_t>(py) * desc.width + static_cast<uint64_t>(px)] =
        make_ushort4(
            dwa_to_linear_bits(float_to_half_bits(r), linear_lut),
            dwa_to_linear_bits(float_to_half_bits(g), linear_lut),
            dwa_to_linear_bits(float_to_half_bits(b), linear_lut),
            float_to_half_bits(1.0f));
}
}

bool LoadDwabFrameCuda(
    const std::filesystem::path& path,
    DecodedFrame& out_frame,
    std::wstring& error)
{
    error.clear();
    out_frame = {};
    const auto started = Clock::now();
    const bool debug_dwab = std::getenv("EXR_PLAYER_CUDA_DWAB_DEBUG") != nullptr;
    const bool timing_dwab = std::getenv("EXR_PLAYER_CUDA_DWAB_TIMING") != nullptr;
    DwaStageTimes stage;

    thread_local ThreadCudaState cuda_state;
    if (!EnsureThreadCuda(cuda_state, error))
        return false;
    if (!EnsureDwaLinearLut(cuda_state, error))
        return false;

    auto mark = Clock::now();
    exr_context_t ctxt = nullptr;
    exr_context_initializer_t ctxtinit = EXR_DEFAULT_CONTEXT_INITIALIZER;
    exr_result_t rv = exr_start_read(&ctxt, path.string().c_str(), &ctxtinit);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"exr_start_read failed: " + Widen(exr_get_default_error_message(rv));
        return false;
    }

    auto finish_context = [&]() {
        if (ctxt) exr_finish(&ctxt);
    };

    exr_attr_box2i_t dw {};
    int32_t chunk_count = 0;
    int scanlines_per_chunk = 0;
    rv = exr_get_data_window(ctxt, 0, &dw);
    if (rv == EXR_ERR_SUCCESS)
        rv = exr_get_chunk_count(ctxt, 0, &chunk_count);
    if (rv == EXR_ERR_SUCCESS)
        rv = exr_get_scanlines_per_chunk(ctxt, 0, &scanlines_per_chunk);
    stage.open_ms += MsSince(mark);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"EXR chunk query failed: " + Widen(exr_get_default_error_message(rv));
        finish_context();
        return false;
    }

    const int width = dw.max.x - dw.min.x + 1;
    const int height = dw.max.y - dw.min.y + 1;
    if (width <= 0 || height <= 0 || width > 65535 || scanlines_per_chunk > 65535)
    {
        error = L"Unsupported frame dimensions for experimental CUDA DWAB decoder.";
        finish_context();
        return false;
    }

    std::vector<uint16_t> all_dc;
    std::vector<uint16_t> all_ac;
    std::vector<uint32_t> ac_offsets;
    std::vector<uint32_t> ac_counts;
    std::vector<GpuBlockDesc> blocks;
    std::vector<uint8_t> packed;
    std::vector<uint16_t> chunk_ac;
    std::vector<uint16_t> chunk_dc;
    std::vector<uint8_t> huf_spare;
    libdeflate_decompressor* dc_decompressor = libdeflate_alloc_decompressor();
    if (!dc_decompressor)
    {
        error = L"Failed to allocate libdeflate decompressor.";
        finish_context();
        return false;
    }

    const int total_blocks_x = (width + 7) / 8;
    const int total_blocks_y = (height + 7) / 8;
    const size_t total_plane_blocks = static_cast<size_t>(total_blocks_x) * static_cast<size_t>(total_blocks_y);
    const size_t total_component_blocks = total_plane_blocks * 3;
    blocks.reserve(total_plane_blocks);
    all_dc.reserve(total_component_blocks);
    ac_offsets.reserve(total_component_blocks);
    ac_counts.reserve(total_component_blocks);
    all_ac.reserve(total_component_blocks * 36);

    for (int chunk = 0; chunk < chunk_count; ++chunk)
    {
        mark = Clock::now();
        exr_chunk_info_t cinfo {};
        const int y = dw.min.y + (chunk * scanlines_per_chunk);
        rv = exr_read_scanline_chunk_info(ctxt, 0, y, &cinfo);
        if (rv != EXR_ERR_SUCCESS)
        {
            error = L"exr_read_scanline_chunk_info failed: " + Widen(exr_get_default_error_message(rv));
            libdeflate_free_decompressor(dc_decompressor);
            finish_context();
            return false;
        }

        packed.resize(static_cast<size_t>(cinfo.packed_size));
        rv = exr_read_chunk(ctxt, 0, &cinfo, packed.data());
        if (rv != EXR_ERR_SUCCESS)
        {
            error = L"exr_read_chunk failed: " + Widen(exr_get_default_error_message(rv));
            libdeflate_free_decompressor(dc_decompressor);
            finish_context();
            return false;
        }
        stage.read_ms += MsSince(mark);

        mark = Clock::now();
        DwaChunkSections sections;
        if (!ParseDwaSections(packed.data(), packed.size(), sections))
        {
            error = L"DWAB section parse failed.";
            libdeflate_free_decompressor(dc_decompressor);
            finish_context();
            return false;
        }
        stage.host_pack_ms += MsSince(mark);

        mark = Clock::now();
        if (!DecompressAc(
                sections.ac,
                static_cast<size_t>(sections.counters[AC_COMPRESSED_SIZE]),
                sections.counters[AC_UNCOMPRESSED_COUNT],
                chunk_ac,
                huf_spare,
                error))
        {
            libdeflate_free_decompressor(dc_decompressor);
            finish_context();
            return false;
        }
        stage.ac_ms += MsSince(mark);

        mark = Clock::now();
        if (!DecompressDc(
                sections.dc,
                static_cast<size_t>(sections.counters[DC_COMPRESSED_SIZE]),
                sections.counters[DC_UNCOMPRESSED_COUNT],
                dc_decompressor,
                chunk_dc,
                error))
        {
            libdeflate_free_decompressor(dc_decompressor);
            finish_context();
            return false;
        }
        stage.dc_ms += MsSince(mark);

        mark = Clock::now();
        const int chunk_y = cinfo.start_y - dw.min.y;
        const int chunk_height = std::min(scanlines_per_chunk, height - chunk_y);
        const int blocks_x = total_blocks_x;
        const int blocks_y = (chunk_height + 7) / 8;
        const uint32_t plane_blocks = static_cast<uint32_t>(blocks_x * blocks_y);
        const uint32_t component_blocks = plane_blocks * 3u;
        if (debug_dwab && chunk == 0)
        {
            std::wcerr << L"CUDA DWAB debug chunk0:"
                << L" version=" << sections.counters[VERSION]
                << L" acCompression=" << sections.counters[AC_COMPRESSION]
                << L" acCompressed=" << sections.counters[AC_COMPRESSED_SIZE]
                << L" dcCompressed=" << sections.counters[DC_COMPRESSED_SIZE]
                << L" acCount=" << sections.counters[AC_UNCOMPRESSED_COUNT]
                << L" dcCount=" << sections.counters[DC_UNCOMPRESSED_COUNT]
                << L" componentBlocks=" << component_blocks
                << L" blocksX=" << blocks_x
                << L" blocksY=" << blocks_y
                << L" chunkHeight=" << chunk_height
                << L"\n";
            DebugPrintHalfStats(L"dc0", chunk_dc, false);
            DebugPrintHalfStats(L"ac0", chunk_ac, true);
        }
        if (chunk_dc.size() < component_blocks)
        {
            error = L"Unexpected DWAB DC count.";
            libdeflate_free_decompressor(dc_decompressor);
            finish_context();
            return false;
        }

        const uint32_t dc_base = static_cast<uint32_t>(all_dc.size());
        const uint32_t ac_base = static_cast<uint32_t>(all_ac.size());
        const uint32_t meta_base = static_cast<uint32_t>(ac_offsets.size());
        all_dc.insert(all_dc.end(), chunk_dc.begin(), chunk_dc.begin() + component_blocks);
        all_ac.insert(all_ac.end(), chunk_ac.begin(), chunk_ac.end());
        if (!BuildAcMeta(chunk_ac, ac_base, component_blocks, ac_offsets, ac_counts))
        {
            error = L"DWAB AC RLE scan failed.";
            libdeflate_free_decompressor(dc_decompressor);
            finish_context();
            return false;
        }
        if (debug_dwab && chunk == 0)
        {
            uint32_t max_count = 0;
            uint64_t sum_count = 0;
            for (size_t i = meta_base; i < ac_counts.size(); ++i)
            {
                max_count = std::max(max_count, ac_counts[i]);
                sum_count += ac_counts[i];
            }
            std::wcerr << L"CUDA DWAB debug acMeta0:"
                << L" entries=" << (ac_counts.size() - meta_base)
                << L" consumed=" << sum_count
                << L" available=" << chunk_ac.size()
                << L" maxCount=" << max_count
                << L"\n";
            std::wcerr << L"CUDA DWAB debug first dc:";
            for (size_t i = 0; i < std::min<size_t>(12, chunk_dc.size()); ++i)
                std::wcerr << L" 0x" << std::hex << chunk_dc[i] << std::dec;
            std::wcerr << L"\nCUDA DWAB debug first ac:";
            for (size_t i = 0; i < std::min<size_t>(24, chunk_ac.size()); ++i)
                std::wcerr << L" 0x" << std::hex << chunk_ac[i] << std::dec;
            std::wcerr << L"\n";
        }

        for (int by = 0; by < blocks_y; ++by)
        {
            for (int bx = 0; bx < blocks_x; ++bx)
            {
                GpuBlockDesc desc;
                desc.dc_base = dc_base;
                desc.ac_meta_base = meta_base;
                desc.output_base = static_cast<uint64_t>(chunk_y) * static_cast<uint64_t>(width);
                desc.block_x = static_cast<uint16_t>(bx);
                desc.block_y = static_cast<uint16_t>(by);
                desc.width = static_cast<uint16_t>(width);
                desc.height = static_cast<uint16_t>(chunk_height);
                blocks.push_back(desc);
            }
        }
        stage.meta_ms += MsSince(mark);
    }

    libdeflate_free_decompressor(dc_decompressor);
    finish_context();

    const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
    out_frame.width = width;
    out_frame.height = height;
    out_frame.rgba_half.resize(pixel_count * 4);

    const size_t blocks_bytes = blocks.size() * sizeof(GpuBlockDesc);
    const size_t dc_bytes = all_dc.size() * sizeof(uint16_t);
    const size_t ac_bytes = all_ac.size() * sizeof(uint16_t);
    const size_t offsets_bytes = ac_offsets.size() * sizeof(uint32_t);
    const size_t counts_bytes = ac_counts.size() * sizeof(uint32_t);
    const size_t output_bytes = pixel_count * sizeof(ushort4);

    if (!EnsureDeviceBuffer(cuda_state.blocks, blocks_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.dc, dc_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac, ac_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_offsets, offsets_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_counts, counts_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.output, output_bytes, error))
    {
        return false;
    }

    mark = Clock::now();
    if (!CheckCuda(cudaMemcpyAsync(cuda_state.blocks.ptr, blocks.data(), blocks_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync blocks") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.dc.ptr, all_dc.data(), dc_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync dc") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.ac.ptr, all_ac.data(), ac_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync ac") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.ac_offsets.ptr, ac_offsets.data(), offsets_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync ac offsets") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.ac_counts.ptr, ac_counts.data(), counts_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync ac counts"))
    {
        return false;
    }
    if (timing_dwab)
    {
        if (!CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize upload timing"))
            return false;
        stage.upload_ms += MsSince(mark);
        mark = Clock::now();
    }

    DwaCoeffReconstructKernel<<<static_cast<unsigned int>(blocks.size()), 64, 0, cuda_state.stream>>>(
        static_cast<const GpuBlockDesc*>(cuda_state.blocks.ptr),
        static_cast<uint32_t>(blocks.size()),
        static_cast<const uint16_t*>(cuda_state.dc.ptr),
        static_cast<const uint16_t*>(cuda_state.ac.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_offsets.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_counts.ptr),
        static_cast<const uint16_t*>(cuda_state.linear_lut.ptr),
        static_cast<ushort4*>(cuda_state.output.ptr));
    if (!CheckCuda(cudaGetLastError(), error, L"DwaCoeffReconstructKernel"))
        return false;
    if (timing_dwab)
    {
        if (!CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize kernel timing"))
            return false;
        stage.kernel_ms += MsSince(mark);
        mark = Clock::now();
    }

    if (!CheckCuda(cudaMemcpyAsync(out_frame.rgba_half.data(), cuda_state.output.ptr, output_bytes, cudaMemcpyDeviceToHost, cuda_state.stream), error, L"cudaMemcpyAsync output") ||
        !CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize"))
    {
        return false;
    }
    if (timing_dwab)
        stage.download_ms += MsSince(mark);

    const auto ended = Clock::now();
    out_frame.decode_ms = std::chrono::duration<double, std::milli>(ended - started).count();
    out_frame.decoder_name = L"CUDA-DWAB-exp";
    if (timing_dwab)
    {
        std::wcerr << L"CUDA DWAB timing "
            << L"total=" << out_frame.decode_ms
            << L" open=" << stage.open_ms
            << L" read=" << stage.read_ms
            << L" ac=" << stage.ac_ms
            << L" dc=" << stage.dc_ms
            << L" meta=" << stage.meta_ms
            << L" misc=" << stage.host_pack_ms
            << L" h2d=" << stage.upload_ms
            << L" kernel=" << stage.kernel_ms
            << L" d2h=" << stage.download_ms
            << L"\n";
    }
    return true;
}
