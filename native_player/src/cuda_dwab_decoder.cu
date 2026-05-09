#include "cuda_dwab_decoder.h"
#include "cuda_tonemap.h"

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
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <sstream>
#include <thread>
#include <utility>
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

struct HostPinnedBuffer
{
    void* ptr = nullptr;
    size_t bytes = 0;

    ~HostPinnedBuffer()
    {
        if (ptr) cudaFreeHost(ptr);
    }
};

struct ChunkDecodeWork;

struct ThreadCudaState
{
    bool initialized = false;
    cudaStream_t stream = nullptr;
    DeviceBuffer blocks;
    DeviceBuffer dc;
    DeviceBuffer ac;
    DeviceBuffer ac_offsets;
    DeviceBuffer ac_counts;
    DeviceBuffer chunk_dc_bases;
    DeviceBuffer chunk_ac_bases;
    DeviceBuffer chunk_ac_meta_bases;
    DeviceBuffer chunk_plane_blocks;
    DeviceBuffer output;
    DeviceBuffer linear_lut;
    HostPinnedBuffer host_dc;
    HostPinnedBuffer host_ac;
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
    double chunk_wall_ms = 0.0;
    double host_pack_ms = 0.0;
    double upload_ms = 0.0;
    double kernel_ms = 0.0;
    double download_ms = 0.0;
};

struct ChunkDecodeWork
{
    int index = 0;
    int chunk_y = 0;
    int chunk_height = 0;
    int blocks_x = 0;
    int blocks_y = 0;
    uint32_t plane_blocks = 0;
    uint32_t component_blocks = 0;
    std::vector<uint8_t> packed;
    DwaChunkSections sections;
    uint64_t ac_value_count = 0;
    uint64_t dc_value_count = 0;
    uint32_t dc_base = 0;
    uint32_t ac_base = 0;
    uint32_t meta_base = 0;
    uint16_t* dc_dst = nullptr;
    uint16_t* ac_dst = nullptr;
    uint32_t* ac_offsets_dst = nullptr;
    uint32_t* ac_counts_dst = nullptr;
    bool ok = true;
    std::wstring error;
    double ac_ms = 0.0;
    double dc_ms = 0.0;
    double meta_ms = 0.0;
};

struct LibdeflateDecompressor
{
    libdeflate_decompressor* ptr = nullptr;

    LibdeflateDecompressor()
    {
        ptr = libdeflate_alloc_decompressor();
    }

    ~LibdeflateDecompressor()
    {
        if (ptr)
            libdeflate_free_decompressor(ptr);
    }

    LibdeflateDecompressor(const LibdeflateDecompressor&) = delete;
    LibdeflateDecompressor& operator=(const LibdeflateDecompressor&) = delete;
};

constexpr int kFastHufMaxCodeLen = 58;
constexpr int kFastHufTableBits = 12;
constexpr int kFastHufIndexShift = 64 - kFastHufTableBits;
constexpr uint32_t kFastHufShortZeroRun = 59;
constexpr uint32_t kFastHufLongZeroRun = 63;
constexpr uint32_t kFastHufShortestLongRun = 2 + kFastHufLongZeroRun - kFastHufShortZeroRun;

struct CachedFastHufDecoder
{
    int rle_symbol = 0;
    uint32_t num_symbols = 0;
    uint8_t min_code_length = 255;
    uint8_t max_code_length = 0;
    uint32_t id_to_symbol[65537] {};
    uint64_t lj_base[kFastHufMaxCodeLen + 2] {};
    uint64_t lj_offset[kFastHufMaxCodeLen + 1] {};
    int table_symbol[1 << kFastHufTableBits] {};
    uint8_t table_code_len[1 << kFastHufTableBits] {};
    uint64_t table_min = 0xffffffffffffffffull;
    std::vector<uint8_t> table_bytes;
    uint32_t im = 0;
    uint32_t iM = 0;
};

using Clock = std::chrono::high_resolution_clock;

bool DecodeChunkPayload(ChunkDecodeWork& work);
bool UseCachedHuf();

class ChunkThreadPool
{
public:
    static ChunkThreadPool& Instance()
    {
        static ChunkThreadPool pool;
        return pool;
    }

    void Run(std::vector<ChunkDecodeWork>& chunk_work, int requested_threads)
    {
        const int total = static_cast<int>(chunk_work.size());
        if (total <= 0)
            return;

        EnsureThreads(std::max(1, requested_threads));
        if (workers_.empty())
        {
            for (ChunkDecodeWork& work : chunk_work)
                DecodeChunkPayload(work);
            return;
        }

        Batch batch;
        batch.work = &chunk_work;
        batch.remaining.store(total, std::memory_order_relaxed);

        {
            std::scoped_lock lock(mutex_);
            for (int i = 0; i < total; ++i)
                tasks_.push_back(Task { &batch, i });
        }
        cv_.notify_all();

        std::unique_lock lock(batch.mutex);
        batch.cv.wait(lock, [&batch] {
            return batch.remaining.load(std::memory_order_acquire) == 0;
        });
    }

    ~ChunkThreadPool()
    {
        {
            std::scoped_lock lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (std::thread& worker : workers_)
        {
            if (worker.joinable())
                worker.join();
        }
    }

private:
    struct Batch
    {
        std::vector<ChunkDecodeWork>* work = nullptr;
        std::atomic<int> remaining { 0 };
        std::mutex mutex;
        std::condition_variable cv;
    };

    struct Task
    {
        Batch* batch = nullptr;
        int index = 0;
    };

    ChunkThreadPool() = default;
    ChunkThreadPool(const ChunkThreadPool&) = delete;
    ChunkThreadPool& operator=(const ChunkThreadPool&) = delete;

    void EnsureThreads(int requested_threads)
    {
        std::scoped_lock lock(mutex_);
        while (!stop_ && static_cast<int>(workers_.size()) < requested_threads)
        {
            workers_.emplace_back([this] {
                WorkerMain();
            });
        }
    }

    void WorkerMain()
    {
        for (;;)
        {
            Task task;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] {
                    return stop_ || !tasks_.empty();
                });
                if (stop_ && tasks_.empty())
                    return;
                task = tasks_.front();
                tasks_.pop_front();
            }

            DecodeChunkPayload((*task.batch->work)[static_cast<size_t>(task.index)]);
            if (task.batch->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                std::scoped_lock batch_lock(task.batch->mutex);
                task.batch->cv.notify_one();
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Task> tasks_;
    std::vector<std::thread> workers_;
    bool stop_ = false;
};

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

bool EnsureHostPinnedBuffer(HostPinnedBuffer& buffer, size_t bytes, std::wstring& error)
{
    if (bytes == 0) return true;
    if (buffer.bytes >= bytes)
        return true;
    if (buffer.ptr)
    {
        cudaFreeHost(buffer.ptr);
        buffer.ptr = nullptr;
        buffer.bytes = 0;
    }
    const cudaError_t rc = cudaHostAlloc(&buffer.ptr, bytes, cudaHostAllocDefault);
    if (rc != cudaSuccess)
    {
        error = L"cudaHostAlloc failed: " + Widen(cudaGetErrorString(rc));
        return false;
    }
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
    int least_priority = 0;
    int greatest_priority = 0;
    const cudaError_t priority_rc = cudaDeviceGetStreamPriorityRange(&least_priority, &greatest_priority);
    if (priority_rc == cudaSuccess)
    {
        if (!CheckCuda(cudaStreamCreateWithPriority(&state.stream, cudaStreamNonBlocking, least_priority), error, L"cudaStreamCreateWithPriority"))
            return false;
    }
    else if (!CheckCuda(cudaStreamCreateWithFlags(&state.stream, cudaStreamNonBlocking), error, L"cudaStreamCreateWithFlags"))
    {
        return false;
    }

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

uint32_t ReadLE32(const uint8_t* data)
{
    return static_cast<uint32_t>(data[0]) |
        (static_cast<uint32_t>(data[1]) << 8) |
        (static_cast<uint32_t>(data[2]) << 16) |
        (static_cast<uint32_t>(data[3]) << 24);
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

uint64_t HashHufTable(uint32_t im, uint32_t iM, const uint8_t* table, size_t table_size)
{
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&](uint8_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    for (int shift = 0; shift < 32; shift += 8)
        mix(static_cast<uint8_t>(im >> shift));
    for (int shift = 0; shift < 32; shift += 8)
        mix(static_cast<uint8_t>(iM >> shift));
    for (size_t i = 0; i < table_size; ++i)
        mix(table[i]);
    return hash;
}

uint64_t ReadBE64Safe(const uint8_t* data)
{
    uint64_t value = 0;
    std::memcpy(&value, data, sizeof(value));
#if defined(_MSC_VER)
    return _byteswap_uint64(value);
#else
    return __builtin_bswap64(value);
#endif
}

uint64_t FastHufReadBits(int num_bits, uint64_t& bits, int& bit_count, const uint8_t*& cursor)
{
    while (bit_count < num_bits)
    {
        bits = (bits << 8) | static_cast<uint64_t>(*cursor++);
        bit_count += 8;
    }
    bit_count -= num_bits;
    return (bits >> bit_count) & ((1ull << num_bits) - 1ull);
}

void FastHufRefill(
    uint64_t& buffer,
    int num_bits,
    uint64_t& buffer_back,
    int& buffer_back_bits,
    const uint8_t*& cursor,
    uint64_t& bits_left)
{
    int need_bits = 0;
    do
    {
        if (num_bits > 0)
        {
            need_bits = 64 - num_bits;
            buffer |= buffer_back >> num_bits;
            if (buffer_back_bits >= need_bits)
            {
                buffer_back <<= need_bits;
                buffer_back_bits -= need_bits;
                break;
            }
            num_bits += buffer_back_bits;
            buffer_back_bits = 0;
        }
        else
        {
            buffer = buffer_back;
            num_bits = buffer_back_bits;
            buffer_back_bits = 0;
        }

        if (buffer_back_bits <= 0)
        {
            if (bits_left >= 64)
            {
                buffer_back = ReadBE64Safe(cursor);
                buffer_back_bits = 64;
                cursor += sizeof(uint64_t);
                bits_left -= 64;
            }
            else
            {
                uint64_t shift = 56;
                buffer_back = 0;
                buffer_back_bits = 64;
                while (bits_left >= 8)
                {
                    buffer_back |= static_cast<uint64_t>(*cursor++) << shift;
                    shift -= 8;
                    bits_left -= 8;
                }
                if (bits_left > 0)
                {
                    buffer_back |= static_cast<uint64_t>(*cursor++) << shift;
                    bits_left = 0;
                }
            }
        }
    } while (num_bits < 64);
}

bool BuildCachedFastHufDecoder(
    CachedFastHufDecoder& decoder,
    const uint8_t* table,
    size_t table_size,
    uint32_t im,
    uint32_t iM)
{
    if (!table || table_size == 0 || im > iM || iM > 65536)
        return false;

    uint64_t base[kFastHufMaxCodeLen + 1];
    uint64_t offset[kFastHufMaxCodeLen + 1];
    size_t code_count[kFastHufMaxCodeLen + 1];
    uint64_t mapping[kFastHufMaxCodeLen + 1];
    for (int i = 0; i <= kFastHufMaxCodeLen; ++i)
    {
        base[i] = 0xffffffffffffffffull;
        offset[i] = 0;
        code_count[i] = 0;
        mapping[i] = static_cast<uint64_t>(-1);
    }

    decoder.rle_symbol = static_cast<int>(iM);
    decoder.num_symbols = 0;
    decoder.min_code_length = 255;
    decoder.max_code_length = 0;
    decoder.im = im;
    decoder.iM = iM;

    const uint8_t* cursor = table;
    const uint8_t* end = table + table_size;
    uint64_t bits = 0;
    int bit_count = 0;

    for (uint64_t symbol = im; symbol <= static_cast<uint64_t>(iM); ++symbol)
    {
        if (cursor >= end)
            return false;
        const uint64_t code_len = FastHufReadBits(6, bits, bit_count, cursor);
        if (code_len < kFastHufShortZeroRun)
        {
            if (code_len == 0)
                continue;
            if (code_len > kFastHufMaxCodeLen)
                return false;
            decoder.min_code_length = std::min<uint8_t>(decoder.min_code_length, static_cast<uint8_t>(code_len));
            decoder.max_code_length = std::max<uint8_t>(decoder.max_code_length, static_cast<uint8_t>(code_len));
            ++code_count[code_len];
        }
        else if (code_len == kFastHufLongZeroRun)
        {
            if (cursor >= end)
                return false;
            symbol += FastHufReadBits(8, bits, bit_count, cursor) + kFastHufShortestLongRun - 1;
        }
        else
        {
            symbol += code_len - kFastHufShortZeroRun + 1;
        }
        if (symbol > static_cast<uint64_t>(iM))
            return false;
    }

    for (int i = 0; i < kFastHufMaxCodeLen; ++i)
        decoder.num_symbols += static_cast<uint32_t>(code_count[i]);
    if (decoder.num_symbols == 0 || decoder.num_symbols > 65537)
        return false;

    double count_tmp[kFastHufMaxCodeLen + 1] {};
    for (int len = decoder.min_code_length; len <= decoder.max_code_length; ++len)
    {
        count_tmp[len] = static_cast<double>(code_count[len]) *
            static_cast<double>(2ll << (decoder.max_code_length - len));
    }
    for (int len = decoder.min_code_length; len <= decoder.max_code_length; ++len)
    {
        double tmp = 0.0;
        for (int k = len + 1; k <= decoder.max_code_length; ++k)
            tmp += count_tmp[k];
        tmp /= static_cast<double>(2ll << (decoder.max_code_length - len));
        base[len] = static_cast<uint64_t>(std::ceil(tmp));
    }

    offset[decoder.max_code_length] = 0;
    for (int i = decoder.max_code_length - 1; i >= decoder.min_code_length; --i)
        offset[i] = offset[i + 1] + code_count[i + 1];

    for (int i = decoder.min_code_length; i <= decoder.max_code_length; ++i)
        mapping[i] = offset[i];

    cursor = table;
    bits = 0;
    bit_count = 0;
    for (uint64_t symbol = im; symbol <= static_cast<uint64_t>(iM); ++symbol)
    {
        const uint64_t code_len = FastHufReadBits(6, bits, bit_count, cursor);
        if (code_len < kFastHufShortZeroRun)
        {
            if (code_len == 0)
                continue;
            if (mapping[code_len] >= decoder.num_symbols)
                return false;
            decoder.id_to_symbol[mapping[code_len]++] = static_cast<uint32_t>(symbol);
        }
        else if (code_len == kFastHufLongZeroRun)
        {
            symbol += FastHufReadBits(8, bits, bit_count, cursor) + kFastHufShortestLongRun - 1;
        }
        else
        {
            symbol += code_len - kFastHufShortZeroRun + 1;
        }
    }

    for (int i = 0; i <= kFastHufMaxCodeLen; ++i)
        decoder.lj_base[i] = (base[i] != 0xffffffffffffffffull) ? (base[i] << (64 - i)) : 0xffffffffffffffffull;
    decoder.lj_base[kFastHufMaxCodeLen + 1] = 0;
    decoder.lj_offset[0] = offset[0] - decoder.lj_base[0];
    for (int i = 1; i <= kFastHufMaxCodeLen; ++i)
        decoder.lj_offset[i] = offset[i] - (decoder.lj_base[i] >> (64 - i));

    for (uint64_t i = 0; i < (1ull << kFastHufTableBits); ++i)
    {
        const uint64_t value = i << kFastHufIndexShift;
        decoder.table_symbol[i] = 0xffff;
        decoder.table_code_len[i] = 0;
        for (int code_len = decoder.min_code_length; code_len <= decoder.max_code_length; ++code_len)
        {
            if (decoder.lj_base[code_len] <= value)
            {
                decoder.table_code_len[i] = static_cast<uint8_t>(code_len);
                const uint64_t id = decoder.lj_offset[code_len] + (value >> (64 - code_len));
                if (id >= decoder.num_symbols)
                    return false;
                decoder.table_symbol[i] = static_cast<int>(decoder.id_to_symbol[id]);
                break;
            }
        }
    }

    int min_idx = kFastHufTableBits;
    while (min_idx > 0 && decoder.lj_base[min_idx] == 0xffffffffffffffffull)
        --min_idx;
    decoder.table_min = (min_idx < 0) ? 0xffffffffffffffffull : decoder.lj_base[min_idx];
    decoder.table_bytes.assign(table, table + table_size);
    return true;
}

exr_result_t CachedFastHufDecode(
    const CachedFastHufDecoder& decoder,
    const uint8_t* src,
    uint64_t src_bits,
    uint16_t* dst,
    uint64_t dst_count)
{
    if (!src || !dst)
        return EXR_ERR_INVALID_ARGUMENT;
    if (src_bits <= 128)
        return EXR_ERR_INVALID_ARGUMENT;

    uint64_t bits_left = src_bits - 128;
    const uint8_t* cursor = src + 16;
    uint64_t buffer = ReadBE64Safe(src);
    uint64_t buffer_back = ReadBE64Safe(src + 8);
    int buffer_bits = 64;
    int buffer_back_bits = 64;
    uint64_t dst_index = 0;

    while (dst_index < dst_count)
    {
        int symbol = 0;
        int code_len = 0;
        if (decoder.table_min <= buffer)
        {
            const int table_index = static_cast<int>(buffer >> kFastHufIndexShift);
            code_len = decoder.table_code_len[table_index];
            symbol = decoder.table_symbol[table_index];
            if (code_len <= 0)
                return EXR_ERR_CORRUPT_CHUNK;
        }
        else
        {
            if (buffer_bits < 64)
            {
                FastHufRefill(buffer, buffer_bits, buffer_back, buffer_back_bits, cursor, bits_left);
                buffer_bits = 64;
            }
            code_len = kFastHufTableBits + 1;
            while (decoder.lj_base[code_len] > buffer)
                ++code_len;
            if (code_len > decoder.max_code_length)
                return EXR_ERR_CORRUPT_CHUNK;
            const uint64_t id = decoder.lj_offset[code_len] + (buffer >> (64 - code_len));
            if (id >= decoder.num_symbols)
                return EXR_ERR_CORRUPT_CHUNK;
            symbol = static_cast<int>(decoder.id_to_symbol[id]);
        }

        buffer <<= code_len;
        buffer_bits -= code_len;

        if (symbol == decoder.rle_symbol)
        {
            if (buffer_bits < 8)
            {
                FastHufRefill(buffer, buffer_bits, buffer_back, buffer_back_bits, cursor, bits_left);
                buffer_bits = 64;
            }
            const uint32_t rle_count = static_cast<uint32_t>(buffer >> 56);
            if (dst_index < 1 || rle_count == 0 || dst_index + rle_count > dst_count)
                return EXR_ERR_CORRUPT_CHUNK;
            std::fill_n(dst + dst_index, rle_count, dst[dst_index - 1]);
            dst_index += rle_count;
            buffer <<= 8;
            buffer_bits -= 8;
        }
        else
        {
            dst[dst_index++] = static_cast<uint16_t>(symbol);
        }

        if (buffer_bits < kFastHufTableBits)
        {
            FastHufRefill(buffer, buffer_bits, buffer_back, buffer_back_bits, cursor, bits_left);
            buffer_bits = 64;
        }
    }

    return bits_left == 0 ? EXR_ERR_SUCCESS : EXR_ERR_CORRUPT_CHUNK;
}

exr_result_t CachedFastHufDecodeWithMeta(
    const CachedFastHufDecoder& decoder,
    const uint8_t* src,
    uint64_t src_bits,
    uint16_t* dst,
    uint64_t dst_count,
    uint32_t ac_base = 0,
    uint32_t component_blocks = 0,
    uint32_t* ac_offsets = nullptr,
    uint32_t* ac_counts = nullptr,
    bool* built_meta = nullptr)
{
    if (!src || !dst)
        return EXR_ERR_INVALID_ARGUMENT;
    if (src_bits <= 128)
        return EXR_ERR_INVALID_ARGUMENT;
    if (built_meta)
        *built_meta = false;

    uint64_t bits_left = src_bits - 128;
    const uint8_t* cursor = src + 16;
    uint64_t buffer = ReadBE64Safe(src);
    uint64_t buffer_back = ReadBE64Safe(src + 8);
    int buffer_bits = 64;
    int buffer_back_bits = 64;
    uint64_t dst_index = 0;
    const bool build_meta = ac_offsets && ac_counts && component_blocks > 0;
    uint32_t meta_block = 0;
    uint32_t block_start = 0;
    int dct_comp = 1;

    auto observe_ac_value = [&](uint64_t index, uint16_t value) -> bool {
        if (!build_meta || meta_block >= component_blocks)
            return true;
        if ((value & 0xff00u) == 0xff00u)
        {
            const int run = value & 0xffu;
            dct_comp += (run == 0) ? 64 : run;
        }
        else
        {
            ++dct_comp;
        }
        if (dct_comp >= 64)
        {
            const uint32_t cursor_after = static_cast<uint32_t>(index + 1);
            ac_offsets[meta_block] = ac_base + block_start;
            ac_counts[meta_block] = cursor_after - block_start;
            ++meta_block;
            block_start = cursor_after;
            dct_comp = 1;
        }
        return true;
    };

    while (dst_index < dst_count)
    {
        int symbol = 0;
        int code_len = 0;
        if (decoder.table_min <= buffer)
        {
            const int table_index = static_cast<int>(buffer >> kFastHufIndexShift);
            code_len = decoder.table_code_len[table_index];
            symbol = decoder.table_symbol[table_index];
            if (code_len <= 0)
                return EXR_ERR_CORRUPT_CHUNK;
        }
        else
        {
            if (buffer_bits < 64)
            {
                FastHufRefill(buffer, buffer_bits, buffer_back, buffer_back_bits, cursor, bits_left);
                buffer_bits = 64;
            }
            code_len = kFastHufTableBits + 1;
            while (decoder.lj_base[code_len] > buffer)
                ++code_len;
            if (code_len > decoder.max_code_length)
                return EXR_ERR_CORRUPT_CHUNK;
            const uint64_t id = decoder.lj_offset[code_len] + (buffer >> (64 - code_len));
            if (id >= decoder.num_symbols)
                return EXR_ERR_CORRUPT_CHUNK;
            symbol = static_cast<int>(decoder.id_to_symbol[id]);
        }

        buffer <<= code_len;
        buffer_bits -= code_len;

        if (symbol == decoder.rle_symbol)
        {
            if (buffer_bits < 8)
            {
                FastHufRefill(buffer, buffer_bits, buffer_back, buffer_back_bits, cursor, bits_left);
                buffer_bits = 64;
            }
            const uint32_t rle_count = static_cast<uint32_t>(buffer >> 56);
            if (dst_index < 1 || rle_count == 0 || dst_index + rle_count > dst_count)
                return EXR_ERR_CORRUPT_CHUNK;
            const uint16_t repeated = dst[dst_index - 1];
            for (uint32_t i = 0; i < rle_count; ++i)
            {
                const uint64_t out_index = dst_index + i;
                dst[out_index] = repeated;
                if (!observe_ac_value(out_index, repeated))
                    return EXR_ERR_CORRUPT_CHUNK;
            }
            dst_index += rle_count;
            buffer <<= 8;
            buffer_bits -= 8;
        }
        else
        {
            const uint16_t value = static_cast<uint16_t>(symbol);
            dst[dst_index] = value;
            if (!observe_ac_value(dst_index, value))
                return EXR_ERR_CORRUPT_CHUNK;
            ++dst_index;
        }

        if (buffer_bits < kFastHufTableBits)
        {
            FastHufRefill(buffer, buffer_bits, buffer_back, buffer_back_bits, cursor, bits_left);
            buffer_bits = 64;
        }
    }

    if (build_meta && meta_block < component_blocks)
        return EXR_ERR_CORRUPT_CHUNK;
    if (built_meta)
        *built_meta = build_meta;
    return bits_left == 0 ? EXR_ERR_SUCCESS : EXR_ERR_CORRUPT_CHUNK;
}

std::shared_ptr<const CachedFastHufDecoder> GetCachedFastHufDecoder(
    const uint8_t* table,
    size_t table_size,
    uint32_t im,
    uint32_t iM)
{
    static std::mutex mutex;
    static std::unordered_map<uint64_t, std::vector<std::shared_ptr<CachedFastHufDecoder>>> cache;
    thread_local uint64_t last_hash = 0;
    thread_local std::shared_ptr<const CachedFastHufDecoder> last_decoder;

    const uint64_t hash = HashHufTable(im, iM, table, table_size);
    if (last_decoder &&
        last_hash == hash &&
        last_decoder->im == im &&
        last_decoder->iM == iM &&
        last_decoder->table_bytes.size() == table_size &&
        std::memcmp(last_decoder->table_bytes.data(), table, table_size) == 0)
    {
        return last_decoder;
    }

    {
        std::scoped_lock lock(mutex);
        auto found = cache.find(hash);
        if (found != cache.end())
        {
            for (const auto& decoder : found->second)
            {
                if (decoder->im == im &&
                    decoder->iM == iM &&
                    decoder->table_bytes.size() == table_size &&
                    std::memcmp(decoder->table_bytes.data(), table, table_size) == 0)
                {
                    last_hash = hash;
                    last_decoder = decoder;
                    return decoder;
                }
            }
        }
    }

    auto decoder = std::make_shared<CachedFastHufDecoder>();
    if (!BuildCachedFastHufDecoder(*decoder, table, table_size, im, iM))
        return {};

    std::scoped_lock lock(mutex);
    cache[hash].push_back(decoder);
    last_hash = hash;
    last_decoder = decoder;
    return decoder;
}

exr_result_t CachedFastHufDecompress(
    const uint8_t* compressed,
    uint64_t compressed_size,
    uint16_t* out,
    uint64_t output_count,
    uint32_t ac_base = 0,
    uint32_t component_blocks = 0,
    uint32_t* ac_offsets = nullptr,
    uint32_t* ac_counts = nullptr,
    bool* built_meta = nullptr)
{
    if (built_meta)
        *built_meta = false;
    if (!compressed || !out)
        return EXR_ERR_INVALID_ARGUMENT;
    if (compressed_size < 20)
        return output_count == 0 ? EXR_ERR_SUCCESS : EXR_ERR_INVALID_ARGUMENT;

    const uint32_t im = ReadLE32(compressed);
    const uint32_t iM = ReadLE32(compressed + 4);
    const uint32_t table_size = ReadLE32(compressed + 8);
    const uint32_t bit_count = ReadLE32(compressed + 12);
    if (im > iM || iM > 65536 || bit_count <= 128)
        return EXR_ERR_INVALID_ARGUMENT;

    const uint64_t data_offset = 20ull + static_cast<uint64_t>(table_size);
    const uint64_t data_bytes = (static_cast<uint64_t>(bit_count) + 7ull) / 8ull;
    if (data_offset > compressed_size || data_offset + data_bytes > compressed_size)
        return EXR_ERR_OUT_OF_MEMORY;

    const uint8_t* table = compressed + 20;
    const uint8_t* data = compressed + data_offset;
    std::shared_ptr<const CachedFastHufDecoder> decoder = GetCachedFastHufDecoder(table, table_size, im, iM);
    if (!decoder)
        return EXR_ERR_INVALID_ARGUMENT;
    if (ac_offsets && ac_counts && component_blocks > 0)
    {
        return CachedFastHufDecodeWithMeta(
            *decoder,
            data,
            bit_count,
            out,
            output_count,
            ac_base,
            component_blocks,
            ac_offsets,
            ac_counts,
            built_meta);
    }

    return CachedFastHufDecode(*decoder, data, bit_count, out, output_count);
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

bool DecompressAcTo(
    const uint8_t* compressed,
    size_t compressed_size,
    uint64_t output_count,
    uint16_t* out,
    uint32_t ac_base,
    uint32_t component_blocks,
    uint32_t* ac_offsets,
    uint32_t* ac_counts,
    bool& built_meta,
    std::vector<uint8_t>& spare,
    std::wstring& error)
{
    built_meta = false;
    const uint64_t spare_bytes = internal_exr_huf_decompress_spare_bytes();
    if (spare.size() != spare_bytes)
        spare.resize(static_cast<size_t>(spare_bytes));

    exr_result_t rv = EXR_ERR_INVALID_ARGUMENT;
    if (UseCachedHuf())
    {
        rv = CachedFastHufDecompress(
            compressed,
            static_cast<uint64_t>(compressed_size),
            out,
            output_count,
            ac_base,
            component_blocks,
            ac_offsets,
            ac_counts,
            &built_meta);
    }
    if (rv != EXR_ERR_SUCCESS)
    {
        built_meta = false;
        rv = internal_huf_decompress(
            nullptr,
            compressed,
            static_cast<uint64_t>(compressed_size),
            out,
            output_count,
            spare.data(),
            spare_bytes);
    }
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"internal_huf_decompress failed: " + Widen(exr_get_default_error_message(rv));
        return false;
    }
    return true;
}

bool DecompressDcTo(
    const uint8_t* compressed,
    size_t compressed_size,
    uint64_t output_count,
    libdeflate_decompressor* decompressor,
    uint16_t* out,
    std::vector<uint8_t>& scratch,
    std::wstring& error)
{
    scratch.resize(static_cast<size_t>(output_count) * sizeof(uint16_t));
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
    uint8_t* dst = reinterpret_cast<uint8_t*>(out);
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

bool BuildAcMetaRaw(
    const uint16_t* ac,
    uint64_t ac_count,
    uint32_t ac_base,
    uint32_t component_block_count,
    uint32_t* offsets,
    uint32_t* counts)
{
    const uint16_t* values = ac;
    const uint16_t* const end = values + ac_count;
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
        offsets[block] = ac_base + start;
        counts[block] = cursor - start;
    }
    return true;
}

int GetEnvInt(const char* name, int fallback)
{
    const char* value = std::getenv(name);
    if (!value || !*value)
        return fallback;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value)
        return fallback;
    return static_cast<int>(std::max<long>(0, parsed));
}

bool UseGpuAcMeta()
{
    return GetEnvInt("EXR_PLAYER_CUDA_DWAB_GPU_AC_META", 0) != 0;
}

bool UseCachedHuf()
{
    return GetEnvInt("EXR_PLAYER_CACHED_HUF", 1) != 0;
}

bool UseFusedHufMeta()
{
    return GetEnvInt("EXR_PLAYER_FUSED_HUF_META", 0) != 0;
}

bool UsePreparePinnedMemory()
{
    return GetEnvInt("EXR_PLAYER_PREPARE_PINNED", 1) != 0;
}

bool UseMemoryExrIo()
{
    return GetEnvInt("EXR_PLAYER_MEMORY_EXR_IO", 0) != 0;
}

bool UseParallelChunkRead()
{
    return GetEnvInt("EXR_PLAYER_PARALLEL_CHUNK_READ", 0) != 0;
}

int ParallelChunkReadThreads(int fallback)
{
    return std::max(1, GetEnvInt("EXR_PLAYER_PARALLEL_CHUNK_READ_THREADS", fallback));
}

struct MemoryReadSource
{
    const uint8_t* data = nullptr;
    uint64_t size = 0;
};

int64_t MemoryReadCallback(
    exr_const_context_t,
    void* userdata,
    void* buffer,
    uint64_t size,
    uint64_t offset,
    exr_stream_error_func_ptr_t)
{
    const auto* source = static_cast<const MemoryReadSource*>(userdata);
    if (!source || !source->data || !buffer || offset > source->size || size > source->size - offset)
        return -1;
    std::memcpy(buffer, source->data + offset, static_cast<size_t>(size));
    return static_cast<int64_t>(size);
}

int64_t MemorySizeCallback(exr_const_context_t, void* userdata)
{
    const auto* source = static_cast<const MemoryReadSource*>(userdata);
    return source ? static_cast<int64_t>(source->size) : -1;
}

bool DecodeChunkPayload(ChunkDecodeWork& work)
{
    const bool gpu_ac_meta = UseGpuAcMeta();
    if (!work.ac_dst || !work.dc_dst || (!gpu_ac_meta && (!work.ac_offsets_dst || !work.ac_counts_dst)))
    {
        work.ok = false;
        work.error = L"DWAB chunk decode destination was not initialized.";
        return false;
    }

    thread_local std::vector<uint8_t> huf_spare;
    thread_local std::vector<uint8_t> dc_scratch;
    thread_local LibdeflateDecompressor dc_decompressor;
    if (!dc_decompressor.ptr)
    {
        work.ok = false;
        work.error = L"Failed to allocate libdeflate decompressor.";
        return false;
    }

    auto mark = Clock::now();
    std::wstring error;
    bool ac_meta_built = false;
    const bool fused_huf_meta = !gpu_ac_meta && UseFusedHufMeta();
    if (!DecompressAcTo(
            work.sections.ac,
            static_cast<size_t>(work.sections.counters[AC_COMPRESSED_SIZE]),
            work.ac_value_count,
            work.ac_dst,
            work.ac_base,
            work.component_blocks,
            fused_huf_meta ? work.ac_offsets_dst : nullptr,
            fused_huf_meta ? work.ac_counts_dst : nullptr,
            ac_meta_built,
            huf_spare,
            error))
    {
        work.ok = false;
        work.error = error;
        return false;
    }
    work.ac_ms = MsSince(mark);

    mark = Clock::now();
    if (!DecompressDcTo(
            work.sections.dc,
            static_cast<size_t>(work.sections.counters[DC_COMPRESSED_SIZE]),
            work.dc_value_count,
            dc_decompressor.ptr,
            work.dc_dst,
            dc_scratch,
            error))
    {
        work.ok = false;
        work.error = error;
        return false;
    }
    work.dc_ms = MsSince(mark);

    if (work.dc_value_count < work.component_blocks)
    {
        work.ok = false;
        work.error = L"Unexpected DWAB DC count.";
        return false;
    }

    if (gpu_ac_meta)
    {
        work.meta_ms = 0.0;
        return true;
    }
    if (ac_meta_built)
    {
        work.meta_ms = 0.0;
        return true;
    }

    mark = Clock::now();
    if (!BuildAcMetaRaw(
            work.ac_dst,
            work.ac_value_count,
            work.ac_base,
            work.component_blocks,
            work.ac_offsets_dst,
            work.ac_counts_dst))
    {
        work.ok = false;
        work.error = L"DWAB AC RLE scan failed.";
        return false;
    }
    work.meta_ms = MsSince(mark);
    return true;
}

void DecodeChunks(std::vector<ChunkDecodeWork>& chunk_work, int thread_count)
{
    if (thread_count <= 1)
    {
        for (ChunkDecodeWork& work : chunk_work)
            DecodeChunkPayload(work);
        return;
    }

    ChunkThreadPool::Instance().Run(chunk_work, thread_count);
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

__global__ void DwaCompactReconstructKernel(
    uint32_t total_block_count,
    uint32_t block_start,
    uint32_t blocks_x,
    uint32_t width,
    uint32_t height,
    uint32_t chunk_blocks_y,
    const uint32_t* chunk_dc_bases,
    const uint32_t* chunk_ac_meta_bases,
    const uint32_t* chunk_plane_blocks,
    const uint16_t* dc_values,
    const uint16_t* ac_values,
    const uint32_t* ac_offsets,
    const uint32_t* ac_counts,
    const uint16_t* linear_lut,
    ushort4* output)
{
    const uint32_t block_index = block_start + blockIdx.x;
    const int tid = threadIdx.x;
    if (block_index >= total_block_count || tid >= 64 || blocks_x == 0 || chunk_blocks_y == 0)
        return;

    const uint32_t block_x = block_index % blocks_x;
    const uint32_t global_block_y = block_index / blocks_x;
    if (global_block_y * 8u >= height)
        return;

    const uint32_t chunk_index = global_block_y / chunk_blocks_y;
    const uint32_t local_block_y = global_block_y - chunk_index * chunk_blocks_y;
    const uint32_t local_block = local_block_y * blocks_x + block_x;
    const uint32_t plane_blocks = chunk_plane_blocks[chunk_index];
    if (local_block >= plane_blocks)
        return;

    __shared__ float coeff[3][64];
    for (int comp = 0; comp < 3; ++comp)
        coeff[comp][tid] = 0.0f;
    __syncthreads();

    __shared__ int last_nonzero[3];
    if (tid < 3)
    {
        const uint32_t dc_base = chunk_dc_bases[chunk_index];
        const uint32_t meta_base = chunk_ac_meta_bases[chunk_index];
        const uint32_t dc_index = dc_base + static_cast<uint32_t>(tid) * plane_blocks + local_block;
        coeff[tid][0] = half_xdr_bits_to_float(dc_values[dc_index]);
        last_nonzero[tid] = 0;

        const uint32_t meta_index = meta_base + local_block * 3u + static_cast<uint32_t>(tid);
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

    const uint32_t px = block_x * 8u + static_cast<uint32_t>(tid & 7);
    const uint32_t py = global_block_y * 8u + static_cast<uint32_t>(tid >> 3);
    if (px >= width || py >= height)
        return;

    const float yc = coeff[0][tid];
    const float cb = coeff[1][tid];
    const float cr = coeff[2][tid];

    const float r = yc + 1.5747f * cr;
    const float g = yc - 0.1873f * cb - 0.4682f * cr;
    const float b = yc + 1.8556f * cb;
    output[static_cast<uint64_t>(py) * width + static_cast<uint64_t>(px)] =
        make_ushort4(
            dwa_to_linear_bits(float_to_half_bits(r), linear_lut),
            dwa_to_linear_bits(float_to_half_bits(g), linear_lut),
            dwa_to_linear_bits(float_to_half_bits(b), linear_lut),
            float_to_half_bits(1.0f));
}

bool LaunchCompactReconstruct(
    size_t total_plane_blocks,
    uint32_t blocks_x,
    uint32_t width,
    uint32_t height,
    uint32_t chunk_blocks_y,
    const uint32_t* chunk_dc_bases,
    const uint32_t* chunk_ac_meta_bases,
    const uint32_t* chunk_plane_blocks,
    const uint16_t* dc_values,
    const uint16_t* ac_values,
    const uint32_t* ac_offsets,
    const uint32_t* ac_counts,
    const uint16_t* linear_lut,
    ushort4* output,
    cudaStream_t stream,
    bool cooperative,
    std::wstring& error,
    const wchar_t* label)
{
    if (total_plane_blocks > UINT32_MAX)
    {
        error = L"DWAB reconstruct block count exceeds CUDA kernel address range.";
        return false;
    }

    // Give the graphics queue frequent scheduling points while the streamer is
    // active. A single full-frame grid is fast in isolation, but it can sit on
    // the GPU long enough to disturb vsync cadence.
    constexpr uint32_t kBlocksPerLaunch = 8192;
    const uint32_t total = static_cast<uint32_t>(total_plane_blocks);
    for (uint32_t start = 0; start < total; start += kBlocksPerLaunch)
    {
        const uint32_t count = std::min<uint32_t>(kBlocksPerLaunch, total - start);
        DwaCompactReconstructKernel<<<count, 64, 0, stream>>>(
            total,
            start,
            blocks_x,
            width,
            height,
            chunk_blocks_y,
            chunk_dc_bases,
            chunk_ac_meta_bases,
            chunk_plane_blocks,
            dc_values,
            ac_values,
            ac_offsets,
            ac_counts,
            linear_lut,
            output);
        if (!CheckCuda(cudaGetLastError(), error, label))
            return false;
        if (cooperative && !CheckCuda(cudaStreamSynchronize(stream), error, L"cudaStreamSynchronize cooperative reconstruct"))
            return false;
    }
    return true;
}

__global__ void DwaBuildAcMetaKernel(
    uint32_t chunk_count,
    const uint16_t* ac_values,
    const uint32_t* chunk_ac_bases,
    const uint32_t* chunk_ac_meta_bases,
    const uint32_t* chunk_plane_blocks,
    uint32_t* ac_offsets,
    uint32_t* ac_counts)
{
    const uint32_t chunk_index = blockIdx.x;
    if (chunk_index >= chunk_count || threadIdx.x != 0)
        return;

    const uint32_t ac_base = chunk_ac_bases[chunk_index];
    const uint32_t meta_base = chunk_ac_meta_bases[chunk_index];
    const uint32_t component_blocks = chunk_plane_blocks[chunk_index] * 3u;
    uint32_t cursor = 0;

    for (uint32_t block = 0; block < component_blocks; ++block)
    {
        const uint32_t start = cursor;
        int dct_comp = 1;
        while (dct_comp < 64)
        {
            const uint16_t value = ac_values[ac_base + cursor++];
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
        ac_offsets[meta_base + block] = ac_base + start;
        ac_counts[meta_base + block] = cursor - start;
    }
}

}

CudaDwabPreparedFrame::~CudaDwabPreparedFrame()
{
    if (pinned_dc) cudaFreeHost(pinned_dc);
    if (pinned_ac) cudaFreeHost(pinned_ac);
}

CudaDwabPreparedFrame::CudaDwabPreparedFrame(CudaDwabPreparedFrame&& other) noexcept
{
    *this = std::move(other);
}

CudaDwabPreparedFrame& CudaDwabPreparedFrame::operator=(CudaDwabPreparedFrame&& other) noexcept
{
    if (this == &other)
        return *this;

    if (pinned_dc) cudaFreeHost(pinned_dc);
    if (pinned_ac) cudaFreeHost(pinned_ac);

    width = other.width;
    height = other.height;
    scanlines_per_chunk = other.scanlines_per_chunk;
    total_blocks_x = other.total_blocks_x;
    total_blocks_y = other.total_blocks_y;
    prepare_ms = other.prepare_ms;
    read_ms = other.read_ms;
    cpu_decode_ms = other.cpu_decode_ms;
    ac_huffman_ms = other.ac_huffman_ms;
    dc_decode_ms = other.dc_decode_ms;
    ac_meta_ms = other.ac_meta_ms;
    pinned_dc = other.pinned_dc;
    pinned_ac = other.pinned_ac;
    pinned_dc_capacity = other.pinned_dc_capacity;
    pinned_ac_capacity = other.pinned_ac_capacity;
    dc_count = other.dc_count;
    ac_count = other.ac_count;
    dc = std::move(other.dc);
    ac = std::move(other.ac);
    ac_offsets = std::move(other.ac_offsets);
    ac_counts = std::move(other.ac_counts);
    chunk_dc_bases = std::move(other.chunk_dc_bases);
    chunk_ac_bases = std::move(other.chunk_ac_bases);
    chunk_ac_meta_bases = std::move(other.chunk_ac_meta_bases);
    chunk_plane_blocks = std::move(other.chunk_plane_blocks);

    other.width = 0;
    other.height = 0;
    other.pinned_dc = nullptr;
    other.pinned_ac = nullptr;
    other.pinned_dc_capacity = 0;
    other.pinned_ac_capacity = 0;
    other.dc_count = 0;
    other.ac_count = 0;
    other.prepare_ms = 0.0;
    other.read_ms = 0.0;
    other.cpu_decode_ms = 0.0;
    other.ac_huffman_ms = 0.0;
    other.dc_decode_ms = 0.0;
    other.ac_meta_ms = 0.0;
    return *this;
}

bool PrepareDwabFrameCudaInput(
    const std::filesystem::path& path,
    int chunk_threads,
    CudaDwabPreparedFrame& out_frame,
    std::wstring& error)
{
    error.clear();
    out_frame.width = 0;
    out_frame.height = 0;
    out_frame.scanlines_per_chunk = 0;
    out_frame.total_blocks_x = 0;
    out_frame.total_blocks_y = 0;
    out_frame.prepare_ms = 0.0;
    out_frame.read_ms = 0.0;
    out_frame.cpu_decode_ms = 0.0;
    out_frame.ac_huffman_ms = 0.0;
    out_frame.dc_decode_ms = 0.0;
    out_frame.ac_meta_ms = 0.0;
    out_frame.max_chunk_ac_ms = 0.0;
    out_frame.max_chunk_dc_ms = 0.0;
    out_frame.max_chunk_meta_ms = 0.0;
    out_frame.dc_count = 0;
    out_frame.ac_count = 0;
    out_frame.dc.clear();
    out_frame.ac.clear();
    out_frame.ac_offsets.clear();
    out_frame.ac_counts.clear();
    out_frame.chunk_dc_bases.clear();
    out_frame.chunk_ac_bases.clear();
    out_frame.chunk_ac_meta_bases.clear();
    out_frame.chunk_plane_blocks.clear();
    const auto started = Clock::now();

    auto mark = Clock::now();
    std::vector<uint8_t> memory_file;
    MemoryReadSource memory_source;
    exr_context_t ctxt = nullptr;
    exr_context_initializer_t ctxtinit = EXR_DEFAULT_CONTEXT_INITIALIZER;
    if (UseMemoryExrIo())
    {
        const auto read_mark = Clock::now();
        std::error_code size_ec;
        const uintmax_t file_size = std::filesystem::file_size(path, size_ec);
        if (size_ec || file_size == 0 || file_size > static_cast<uintmax_t>(std::numeric_limits<size_t>::max()))
        {
            error = L"Failed to query EXR file size for memory IO.";
            return false;
        }
        memory_file.resize(static_cast<size_t>(file_size));
        std::ifstream input(path, std::ios::binary);
        if (!input)
        {
            error = L"Failed to open EXR file for memory IO.";
            return false;
        }
        input.read(reinterpret_cast<char*>(memory_file.data()), static_cast<std::streamsize>(memory_file.size()));
        if (!input)
        {
            error = L"Failed to read EXR file for memory IO.";
            return false;
        }
        out_frame.read_ms += MsSince(read_mark);
        memory_source.data = memory_file.data();
        memory_source.size = static_cast<uint64_t>(memory_file.size());
        ctxtinit.user_data = &memory_source;
        ctxtinit.read_fn = MemoryReadCallback;
        ctxtinit.size_fn = MemorySizeCallback;
    }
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

    out_frame.width = width;
    out_frame.height = height;
    out_frame.scanlines_per_chunk = scanlines_per_chunk;
    out_frame.total_blocks_x = (width + 7) / 8;
    out_frame.total_blocks_y = (height + 7) / 8;

    std::vector<ChunkDecodeWork> chunk_work(static_cast<size_t>(chunk_count));
    std::vector<exr_chunk_info_t> chunk_infos(static_cast<size_t>(chunk_count));
    mark = Clock::now();
    for (int chunk = 0; chunk < chunk_count; ++chunk)
    {
        exr_chunk_info_t& cinfo = chunk_infos[static_cast<size_t>(chunk)];
        const int y = dw.min.y + (chunk * scanlines_per_chunk);
        rv = exr_read_scanline_chunk_info(ctxt, 0, y, &cinfo);
        if (rv != EXR_ERR_SUCCESS)
        {
            error = L"exr_read_scanline_chunk_info failed: " + Widen(exr_get_default_error_message(rv));
            finish_context();
            return false;
        }

        ChunkDecodeWork& work = chunk_work[static_cast<size_t>(chunk)];
        work.index = chunk;
        work.chunk_y = cinfo.start_y - dw.min.y;
        work.chunk_height = std::min(scanlines_per_chunk, height - work.chunk_y);
        work.blocks_x = out_frame.total_blocks_x;
        work.blocks_y = (work.chunk_height + 7) / 8;
        work.plane_blocks = static_cast<uint32_t>(work.blocks_x * work.blocks_y);
        work.component_blocks = work.plane_blocks * 3u;
        work.packed.resize(static_cast<size_t>(cinfo.packed_size));
    }

    if (UseParallelChunkRead() && chunk_count > 1)
    {
        std::atomic<int> next_chunk { 0 };
        std::atomic<bool> read_ok { true };
        std::mutex read_error_mutex;
        std::wstring read_error;
        const int read_threads = std::min(chunk_count, ParallelChunkReadThreads(chunk_threads));
        std::vector<std::thread> readers;
        readers.reserve(static_cast<size_t>(read_threads));
        for (int thread = 0; thread < read_threads; ++thread)
        {
            readers.emplace_back([&] {
                for (;;)
                {
                    const int chunk = next_chunk.fetch_add(1, std::memory_order_relaxed);
                    if (chunk >= chunk_count || !read_ok.load(std::memory_order_acquire))
                        break;
                    ChunkDecodeWork& work = chunk_work[static_cast<size_t>(chunk)];
                    exr_chunk_info_t& cinfo = chunk_infos[static_cast<size_t>(chunk)];
                    const exr_result_t read_rv = exr_read_chunk(ctxt, 0, &cinfo, work.packed.data());
                    if (read_rv != EXR_ERR_SUCCESS)
                    {
                        {
                            std::scoped_lock lock(read_error_mutex);
                            if (read_error.empty())
                                read_error = L"exr_read_chunk failed: " + Widen(exr_get_default_error_message(read_rv));
                        }
                        read_ok.store(false, std::memory_order_release);
                        break;
                    }
                }
            });
        }
        for (std::thread& reader : readers)
            reader.join();
        if (!read_ok.load(std::memory_order_acquire))
        {
            error = read_error.empty() ? L"exr_read_chunk failed." : read_error;
            finish_context();
            return false;
        }
    }
    else
    {
        for (int chunk = 0; chunk < chunk_count; ++chunk)
        {
            ChunkDecodeWork& work = chunk_work[static_cast<size_t>(chunk)];
            exr_chunk_info_t& cinfo = chunk_infos[static_cast<size_t>(chunk)];
            rv = exr_read_chunk(ctxt, 0, &cinfo, work.packed.data());
            if (rv != EXR_ERR_SUCCESS)
            {
                error = L"exr_read_chunk failed: " + Widen(exr_get_default_error_message(rv));
                finish_context();
                return false;
            }
        }
    }
    out_frame.read_ms += MsSince(mark);
    finish_context();

    size_t total_ac_values = 0;
    size_t total_dc_values = 0;
    size_t total_meta_values = 0;
    out_frame.chunk_dc_bases.reserve(static_cast<size_t>(chunk_count));
    out_frame.chunk_ac_bases.reserve(static_cast<size_t>(chunk_count));
    out_frame.chunk_ac_meta_bases.reserve(static_cast<size_t>(chunk_count));
    out_frame.chunk_plane_blocks.reserve(static_cast<size_t>(chunk_count));

    for (ChunkDecodeWork& work : chunk_work)
    {
        if (!ParseDwaSections(work.packed.data(), work.packed.size(), work.sections))
        {
            error = L"DWAB section parse failed.";
            return false;
        }
        work.ac_value_count = work.sections.counters[AC_UNCOMPRESSED_COUNT];
        work.dc_value_count = work.sections.counters[DC_UNCOMPRESSED_COUNT];
        if (work.dc_value_count < work.component_blocks)
        {
            error = L"Unexpected DWAB DC count.";
            return false;
        }

        work.dc_base = static_cast<uint32_t>(total_dc_values);
        work.ac_base = static_cast<uint32_t>(total_ac_values);
        work.meta_base = static_cast<uint32_t>(total_meta_values);
        out_frame.chunk_dc_bases.push_back(work.dc_base);
        out_frame.chunk_ac_bases.push_back(work.ac_base);
        out_frame.chunk_ac_meta_bases.push_back(work.meta_base);
        out_frame.chunk_plane_blocks.push_back(work.plane_blocks);
        total_ac_values += static_cast<size_t>(work.ac_value_count);
        total_dc_values += work.component_blocks;
        total_meta_values += work.component_blocks;
    }

    const bool use_pinned_prepare = UsePreparePinnedMemory();
    if (!use_pinned_prepare)
    {
        if (out_frame.pinned_dc)
        {
            cudaFreeHost(out_frame.pinned_dc);
            out_frame.pinned_dc = nullptr;
            out_frame.pinned_dc_capacity = 0;
        }
        if (out_frame.pinned_ac)
        {
            cudaFreeHost(out_frame.pinned_ac);
            out_frame.pinned_ac = nullptr;
            out_frame.pinned_ac_capacity = 0;
        }
        out_frame.dc.resize(total_dc_values);
        out_frame.ac.resize(total_ac_values);
    }
    else if (total_dc_values > 0 && out_frame.pinned_dc_capacity < total_dc_values)
    {
        if (out_frame.pinned_dc)
        {
            cudaFreeHost(out_frame.pinned_dc);
            out_frame.pinned_dc = nullptr;
            out_frame.pinned_dc_capacity = 0;
        }
        const cudaError_t rc = cudaHostAlloc(
            &out_frame.pinned_dc,
            total_dc_values * sizeof(uint16_t),
            cudaHostAllocDefault);
        if (rc != cudaSuccess)
        {
            error = L"cudaHostAlloc prepared dc failed: " + Widen(cudaGetErrorString(rc));
            return false;
        }
        out_frame.pinned_dc_capacity = total_dc_values;
    }
    out_frame.dc_count = total_dc_values;
    if (use_pinned_prepare && total_ac_values > 0 && out_frame.pinned_ac_capacity < total_ac_values)
    {
        if (out_frame.pinned_ac)
        {
            cudaFreeHost(out_frame.pinned_ac);
            out_frame.pinned_ac = nullptr;
            out_frame.pinned_ac_capacity = 0;
        }
        const cudaError_t rc = cudaHostAlloc(
            &out_frame.pinned_ac,
            total_ac_values * sizeof(uint16_t),
            cudaHostAllocDefault);
        if (rc != cudaSuccess)
        {
            error = L"cudaHostAlloc prepared ac failed: " + Widen(cudaGetErrorString(rc));
            return false;
        }
        out_frame.pinned_ac_capacity = total_ac_values;
    }
    out_frame.ac_count = total_ac_values;
    out_frame.ac_offsets.resize(total_meta_values);
    out_frame.ac_counts.resize(total_meta_values);

    for (ChunkDecodeWork& work : chunk_work)
    {
        work.dc_dst = out_frame.DcData() + work.dc_base;
        work.ac_dst = out_frame.AcData() + work.ac_base;
        work.ac_offsets_dst = out_frame.ac_offsets.data() + work.meta_base;
        work.ac_counts_dst = out_frame.ac_counts.data() + work.meta_base;
    }

    chunk_threads = std::min<int>(
        chunk_count,
        std::max(1, chunk_threads));
    mark = Clock::now();
    DecodeChunks(chunk_work, chunk_threads);
    out_frame.cpu_decode_ms = MsSince(mark);
    for (const ChunkDecodeWork& work : chunk_work)
    {
        if (!work.ok)
        {
            error = work.error;
            return false;
        }
        out_frame.ac_huffman_ms += work.ac_ms;
        out_frame.dc_decode_ms += work.dc_ms;
        out_frame.ac_meta_ms += work.meta_ms;
        out_frame.max_chunk_ac_ms = std::max(out_frame.max_chunk_ac_ms, work.ac_ms);
        out_frame.max_chunk_dc_ms = std::max(out_frame.max_chunk_dc_ms, work.dc_ms);
        out_frame.max_chunk_meta_ms = std::max(out_frame.max_chunk_meta_ms, work.meta_ms);
    }

    out_frame.prepare_ms = MsSince(started);
    return true;
}

bool ReconstructPreparedDwabFrameCuda(
    const CudaDwabPreparedFrame& prepared,
    bool gpu_only,
    DecodedFrame& out_frame,
    std::wstring& error)
{
    error.clear();
    out_frame = {};
    if (prepared.width <= 0 || prepared.height <= 0)
    {
        error = L"Prepared DWAB frame is empty.";
        return false;
    }

    const auto started = Clock::now();
    thread_local ThreadCudaState cuda_state;
    if (!EnsureThreadCuda(cuda_state, error))
        return false;
    if (!EnsureDwaLinearLut(cuda_state, error))
        return false;

    const size_t pixel_count = static_cast<size_t>(prepared.width) * static_cast<size_t>(prepared.height);
    out_frame.width = prepared.width;
    out_frame.height = prepared.height;
    if (!gpu_only)
        out_frame.rgba_half.resize(pixel_count * 4);

    const size_t dc_bytes = prepared.DcCount() * sizeof(uint16_t);
    const size_t ac_bytes = prepared.AcCount() * sizeof(uint16_t);
    const size_t offsets_bytes = prepared.ac_offsets.size() * sizeof(uint32_t);
    const size_t counts_bytes = prepared.ac_counts.size() * sizeof(uint32_t);
    const size_t chunk_bases_bytes = prepared.chunk_dc_bases.size() * sizeof(uint32_t);
    const size_t chunk_ac_bases_bytes = prepared.chunk_ac_bases.size() * sizeof(uint32_t);
    const size_t chunk_plane_blocks_bytes = prepared.chunk_plane_blocks.size() * sizeof(uint32_t);
    const size_t output_bytes = pixel_count * sizeof(ushort4);

    if (!EnsureDeviceBuffer(cuda_state.dc, dc_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac, ac_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_offsets, offsets_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_counts, counts_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_dc_bases, chunk_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_ac_bases, chunk_ac_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_ac_meta_bases, chunk_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_plane_blocks, chunk_plane_blocks_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.output, output_bytes, error))
    {
        return false;
    }
    const bool gpu_ac_meta = UseGpuAcMeta();
    if (!CheckCuda(cudaMemcpyAsync(cuda_state.dc.ptr, prepared.DcData(), dc_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared dc") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.ac.ptr, prepared.AcData(), ac_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_dc_bases.ptr, prepared.chunk_dc_bases.data(), chunk_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared dc bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_ac_bases.ptr, prepared.chunk_ac_bases.data(), chunk_ac_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac value bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_ac_meta_bases.ptr, prepared.chunk_ac_meta_bases.data(), chunk_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_plane_blocks.ptr, prepared.chunk_plane_blocks.data(), chunk_plane_blocks_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared plane blocks"))
    {
        return false;
    }

    if (gpu_ac_meta)
    {
        DwaBuildAcMetaKernel<<<static_cast<unsigned int>(prepared.chunk_dc_bases.size()), 1, 0, cuda_state.stream>>>(
            static_cast<uint32_t>(prepared.chunk_dc_bases.size()),
            static_cast<const uint16_t*>(cuda_state.ac.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_ac_bases.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_ac_meta_bases.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_plane_blocks.ptr),
            static_cast<uint32_t*>(cuda_state.ac_offsets.ptr),
            static_cast<uint32_t*>(cuda_state.ac_counts.ptr));
        if (!CheckCuda(cudaGetLastError(), error, L"DwaBuildAcMetaKernel prepared"))
            return false;
    }
    else if (!CheckCuda(cudaMemcpyAsync(cuda_state.ac_offsets.ptr, prepared.ac_offsets.data(), offsets_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared offsets") ||
             !CheckCuda(cudaMemcpyAsync(cuda_state.ac_counts.ptr, prepared.ac_counts.data(), counts_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared counts"))
    {
        return false;
    }

    const size_t total_plane_blocks =
        static_cast<size_t>(prepared.total_blocks_x) * static_cast<size_t>(prepared.total_blocks_y);
    const uint32_t chunk_blocks_y = static_cast<uint32_t>((prepared.scanlines_per_chunk + 7) / 8);
    if (!LaunchCompactReconstruct(
        total_plane_blocks,
        static_cast<uint32_t>(prepared.total_blocks_x),
        static_cast<uint32_t>(prepared.width),
        static_cast<uint32_t>(prepared.height),
        chunk_blocks_y,
        static_cast<const uint32_t*>(cuda_state.chunk_dc_bases.ptr),
        static_cast<const uint32_t*>(cuda_state.chunk_ac_meta_bases.ptr),
        static_cast<const uint32_t*>(cuda_state.chunk_plane_blocks.ptr),
        static_cast<const uint16_t*>(cuda_state.dc.ptr),
        static_cast<const uint16_t*>(cuda_state.ac.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_offsets.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_counts.ptr),
        static_cast<const uint16_t*>(cuda_state.linear_lut.ptr),
        static_cast<ushort4*>(cuda_state.output.ptr),
        cuda_state.stream,
        false,
        error,
        L"DwaCompactReconstructKernel prepared"))
    {
        return false;
    }

    if (gpu_only)
    {
        if (!CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize prepared gpu-only"))
            return false;
    }
    else if (!CheckCuda(cudaMemcpyAsync(out_frame.rgba_half.data(), cuda_state.output.ptr, output_bytes, cudaMemcpyDeviceToHost, cuda_state.stream), error, L"cudaMemcpyAsync prepared output") ||
             !CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize prepared"))
    {
        return false;
    }

    out_frame.decode_ms = MsSince(started);
    out_frame.decoder_name = L"CUDA-DWAB-prepared";
    return true;
}

bool ReconstructPreparedDwabFrameCudaInto(
    const CudaDwabPreparedFrame& prepared,
    uint16_t* out_rgba_half,
    size_t out_rgba_half_count,
    int& out_width,
    int& out_height,
    double& out_decode_ms,
    std::wstring& error)
{
    error.clear();
    out_width = 0;
    out_height = 0;
    out_decode_ms = 0.0;
    if (prepared.width <= 0 || prepared.height <= 0)
    {
        error = L"Prepared DWAB frame is empty.";
        return false;
    }
    if (!out_rgba_half)
    {
        error = L"Output RGBA half buffer is null.";
        return false;
    }

    const size_t pixel_count = static_cast<size_t>(prepared.width) * static_cast<size_t>(prepared.height);
    const size_t output_values = pixel_count * 4;
    if (out_rgba_half_count < output_values)
    {
        error = L"Output RGBA half buffer is too small.";
        return false;
    }

    const auto started = Clock::now();
    thread_local ThreadCudaState cuda_state;
    if (!EnsureThreadCuda(cuda_state, error))
        return false;
    if (!EnsureDwaLinearLut(cuda_state, error))
        return false;

    const size_t dc_bytes = prepared.DcCount() * sizeof(uint16_t);
    const size_t ac_bytes = prepared.AcCount() * sizeof(uint16_t);
    const size_t offsets_bytes = prepared.ac_offsets.size() * sizeof(uint32_t);
    const size_t counts_bytes = prepared.ac_counts.size() * sizeof(uint32_t);
    const size_t chunk_bases_bytes = prepared.chunk_dc_bases.size() * sizeof(uint32_t);
    const size_t chunk_ac_bases_bytes = prepared.chunk_ac_bases.size() * sizeof(uint32_t);
    const size_t chunk_plane_blocks_bytes = prepared.chunk_plane_blocks.size() * sizeof(uint32_t);
    const size_t output_bytes = pixel_count * sizeof(ushort4);

    if (!EnsureDeviceBuffer(cuda_state.dc, dc_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac, ac_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_offsets, offsets_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_counts, counts_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_dc_bases, chunk_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_ac_bases, chunk_ac_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_ac_meta_bases, chunk_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_plane_blocks, chunk_plane_blocks_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.output, output_bytes, error))
    {
        return false;
    }

    const bool gpu_ac_meta = UseGpuAcMeta();
    if (!CheckCuda(cudaMemcpyAsync(cuda_state.dc.ptr, prepared.DcData(), dc_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared dc") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.ac.ptr, prepared.AcData(), ac_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_dc_bases.ptr, prepared.chunk_dc_bases.data(), chunk_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared dc bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_ac_bases.ptr, prepared.chunk_ac_bases.data(), chunk_ac_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac value bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_ac_meta_bases.ptr, prepared.chunk_ac_meta_bases.data(), chunk_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_plane_blocks.ptr, prepared.chunk_plane_blocks.data(), chunk_plane_blocks_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared plane blocks"))
    {
        return false;
    }

    if (gpu_ac_meta)
    {
        DwaBuildAcMetaKernel<<<static_cast<unsigned int>(prepared.chunk_dc_bases.size()), 1, 0, cuda_state.stream>>>(
            static_cast<uint32_t>(prepared.chunk_dc_bases.size()),
            static_cast<const uint16_t*>(cuda_state.ac.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_ac_bases.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_ac_meta_bases.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_plane_blocks.ptr),
            static_cast<uint32_t*>(cuda_state.ac_offsets.ptr),
            static_cast<uint32_t*>(cuda_state.ac_counts.ptr));
        if (!CheckCuda(cudaGetLastError(), error, L"DwaBuildAcMetaKernel prepared into"))
            return false;
    }
    else if (!CheckCuda(cudaMemcpyAsync(cuda_state.ac_offsets.ptr, prepared.ac_offsets.data(), offsets_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared offsets") ||
             !CheckCuda(cudaMemcpyAsync(cuda_state.ac_counts.ptr, prepared.ac_counts.data(), counts_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared counts"))
    {
        return false;
    }

    const size_t total_plane_blocks =
        static_cast<size_t>(prepared.total_blocks_x) * static_cast<size_t>(prepared.total_blocks_y);
    const uint32_t chunk_blocks_y = static_cast<uint32_t>((prepared.scanlines_per_chunk + 7) / 8);
    if (!LaunchCompactReconstruct(
        total_plane_blocks,
        static_cast<uint32_t>(prepared.total_blocks_x),
        static_cast<uint32_t>(prepared.width),
        static_cast<uint32_t>(prepared.height),
        chunk_blocks_y,
        static_cast<const uint32_t*>(cuda_state.chunk_dc_bases.ptr),
        static_cast<const uint32_t*>(cuda_state.chunk_ac_meta_bases.ptr),
        static_cast<const uint32_t*>(cuda_state.chunk_plane_blocks.ptr),
        static_cast<const uint16_t*>(cuda_state.dc.ptr),
        static_cast<const uint16_t*>(cuda_state.ac.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_offsets.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_counts.ptr),
        static_cast<const uint16_t*>(cuda_state.linear_lut.ptr),
        static_cast<ushort4*>(cuda_state.output.ptr),
        cuda_state.stream,
        false,
        error,
        L"DwaCompactReconstructKernel prepared into"))
    {
        return false;
    }

    if (!CheckCuda(cudaMemcpyAsync(out_rgba_half, cuda_state.output.ptr, output_bytes, cudaMemcpyDeviceToHost, cuda_state.stream), error, L"cudaMemcpyAsync prepared into output") ||
        !CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize prepared into"))
    {
        return false;
    }

    out_width = prepared.width;
    out_height = prepared.height;
    out_decode_ms = MsSince(started);
    return true;
}

bool ReconstructPreparedDwabFrameCudaDevice(
    const CudaDwabPreparedFrame& prepared,
    const void*& device_rgba_half,
    int& width,
    int& height,
    std::wstring& error)
{
    error.clear();
    device_rgba_half = nullptr;
    width = 0;
    height = 0;
    if (prepared.width <= 0 || prepared.height <= 0)
    {
        error = L"Prepared DWAB frame is empty.";
        return false;
    }

    thread_local ThreadCudaState cuda_state;
    if (!EnsureThreadCuda(cuda_state, error))
        return false;
    if (!EnsureDwaLinearLut(cuda_state, error))
        return false;

    const size_t pixel_count = static_cast<size_t>(prepared.width) * static_cast<size_t>(prepared.height);
    const size_t dc_bytes = prepared.DcCount() * sizeof(uint16_t);
    const size_t ac_bytes = prepared.AcCount() * sizeof(uint16_t);
    const size_t offsets_bytes = prepared.ac_offsets.size() * sizeof(uint32_t);
    const size_t counts_bytes = prepared.ac_counts.size() * sizeof(uint32_t);
    const size_t chunk_bases_bytes = prepared.chunk_dc_bases.size() * sizeof(uint32_t);
    const size_t chunk_ac_bases_bytes = prepared.chunk_ac_bases.size() * sizeof(uint32_t);
    const size_t chunk_plane_blocks_bytes = prepared.chunk_plane_blocks.size() * sizeof(uint32_t);
    const size_t output_bytes = pixel_count * sizeof(ushort4);

    if (!EnsureDeviceBuffer(cuda_state.dc, dc_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac, ac_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_offsets, offsets_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_counts, counts_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_dc_bases, chunk_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_ac_bases, chunk_ac_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_ac_meta_bases, chunk_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_plane_blocks, chunk_plane_blocks_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.output, output_bytes, error))
    {
        return false;
    }

    const bool gpu_ac_meta = UseGpuAcMeta();
    if (!CheckCuda(cudaMemcpyAsync(cuda_state.dc.ptr, prepared.DcData(), dc_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared dc") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.ac.ptr, prepared.AcData(), ac_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_dc_bases.ptr, prepared.chunk_dc_bases.data(), chunk_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared dc bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_ac_bases.ptr, prepared.chunk_ac_bases.data(), chunk_ac_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac value bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_ac_meta_bases.ptr, prepared.chunk_ac_meta_bases.data(), chunk_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared ac bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_plane_blocks.ptr, prepared.chunk_plane_blocks.data(), chunk_plane_blocks_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared plane blocks"))
    {
        return false;
    }

    if (gpu_ac_meta)
    {
        DwaBuildAcMetaKernel<<<static_cast<unsigned int>(prepared.chunk_dc_bases.size()), 1, 0, cuda_state.stream>>>(
            static_cast<uint32_t>(prepared.chunk_dc_bases.size()),
            static_cast<const uint16_t*>(cuda_state.ac.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_ac_bases.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_ac_meta_bases.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_plane_blocks.ptr),
            static_cast<uint32_t*>(cuda_state.ac_offsets.ptr),
            static_cast<uint32_t*>(cuda_state.ac_counts.ptr));
        if (!CheckCuda(cudaGetLastError(), error, L"DwaBuildAcMetaKernel prepared texture"))
            return false;
    }
    else if (!CheckCuda(cudaMemcpyAsync(cuda_state.ac_offsets.ptr, prepared.ac_offsets.data(), offsets_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared offsets") ||
             !CheckCuda(cudaMemcpyAsync(cuda_state.ac_counts.ptr, prepared.ac_counts.data(), counts_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync prepared counts"))
    {
        return false;
    }

    const size_t total_plane_blocks =
        static_cast<size_t>(prepared.total_blocks_x) * static_cast<size_t>(prepared.total_blocks_y);
    const uint32_t chunk_blocks_y = static_cast<uint32_t>((prepared.scanlines_per_chunk + 7) / 8);
    if (!LaunchCompactReconstruct(
        total_plane_blocks,
        static_cast<uint32_t>(prepared.total_blocks_x),
        static_cast<uint32_t>(prepared.width),
        static_cast<uint32_t>(prepared.height),
        chunk_blocks_y,
        static_cast<const uint32_t*>(cuda_state.chunk_dc_bases.ptr),
        static_cast<const uint32_t*>(cuda_state.chunk_ac_meta_bases.ptr),
        static_cast<const uint32_t*>(cuda_state.chunk_plane_blocks.ptr),
        static_cast<const uint16_t*>(cuda_state.dc.ptr),
        static_cast<const uint16_t*>(cuda_state.ac.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_offsets.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_counts.ptr),
        static_cast<const uint16_t*>(cuda_state.linear_lut.ptr),
        static_cast<ushort4*>(cuda_state.output.ptr),
        cuda_state.stream,
        true,
        error,
        L"DwaCompactReconstructKernel prepared texture") ||
        !CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize prepared texture"))
    {
        return false;
    }

    device_rgba_half = cuda_state.output.ptr;
    width = prepared.width;
    height = prepared.height;
    return true;
}

bool ReconstructPreparedDwabFrameToD3D11Texture(
    const CudaDwabPreparedFrame& prepared,
    ID3D11Texture2D* texture,
    std::wstring& error)
{
    error.clear();
    if (!texture)
    {
        error = L"Target D3D11 texture is null.";
        return false;
    }

    const void* device_rgba_half = nullptr;
    int width = 0;
    int height = 0;
    if (!ReconstructPreparedDwabFrameCudaDevice(prepared, device_rgba_half, width, height, error))
        return false;

    return CudaCopyRGBAHalfDeviceToD3D11Texture(
        device_rgba_half,
        width,
        height,
        texture,
        error);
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
    const bool gpu_only_bench = std::getenv("EXR_PLAYER_CUDA_DWAB_GPU_ONLY") != nullptr;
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

    std::vector<uint32_t> ac_offsets;
    std::vector<uint32_t> ac_counts;
    std::vector<uint32_t> chunk_dc_bases;
    std::vector<uint32_t> chunk_ac_bases;
    std::vector<uint32_t> chunk_ac_meta_bases;
    std::vector<uint32_t> chunk_plane_blocks;
    std::vector<uint8_t> packed;
    std::vector<ChunkDecodeWork> chunk_work(static_cast<size_t>(chunk_count));

    const int total_blocks_x = (width + 7) / 8;
    const int total_blocks_y = (height + 7) / 8;
    const size_t total_plane_blocks = static_cast<size_t>(total_blocks_x) * static_cast<size_t>(total_blocks_y);
    const size_t total_component_blocks = total_plane_blocks * 3;
    ac_offsets.reserve(total_component_blocks);
    ac_counts.reserve(total_component_blocks);
    chunk_dc_bases.reserve(static_cast<size_t>(chunk_count));
    chunk_ac_bases.reserve(static_cast<size_t>(chunk_count));
    chunk_ac_meta_bases.reserve(static_cast<size_t>(chunk_count));
    chunk_plane_blocks.reserve(static_cast<size_t>(chunk_count));

    for (int chunk = 0; chunk < chunk_count; ++chunk)
    {
        mark = Clock::now();
        exr_chunk_info_t cinfo {};
        const int y = dw.min.y + (chunk * scanlines_per_chunk);
        rv = exr_read_scanline_chunk_info(ctxt, 0, y, &cinfo);
        if (rv != EXR_ERR_SUCCESS)
        {
            error = L"exr_read_scanline_chunk_info failed: " + Widen(exr_get_default_error_message(rv));
            finish_context();
            return false;
        }

        ChunkDecodeWork& work = chunk_work[static_cast<size_t>(chunk)];
        work.index = chunk;
        work.chunk_y = cinfo.start_y - dw.min.y;
        work.chunk_height = std::min(scanlines_per_chunk, height - work.chunk_y);
        work.blocks_x = total_blocks_x;
        work.blocks_y = (work.chunk_height + 7) / 8;
        work.plane_blocks = static_cast<uint32_t>(work.blocks_x * work.blocks_y);
        work.component_blocks = work.plane_blocks * 3u;
        work.packed.resize(static_cast<size_t>(cinfo.packed_size));
        rv = exr_read_chunk(ctxt, 0, &cinfo, work.packed.data());
        if (rv != EXR_ERR_SUCCESS)
        {
            error = L"exr_read_chunk failed: " + Widen(exr_get_default_error_message(rv));
            finish_context();
            return false;
        }
        stage.read_ms += MsSince(mark);
    }

    finish_context();

    mark = Clock::now();
    size_t total_ac_values = 0;
    size_t total_dc_values = 0;
    size_t total_meta_values = 0;
    for (ChunkDecodeWork& work : chunk_work)
    {
        if (!ParseDwaSections(work.packed.data(), work.packed.size(), work.sections))
        {
            error = L"DWAB section parse failed.";
            return false;
        }
        work.ac_value_count = work.sections.counters[AC_UNCOMPRESSED_COUNT];
        work.dc_value_count = work.sections.counters[DC_UNCOMPRESSED_COUNT];
        if (work.dc_value_count < work.component_blocks)
        {
            error = L"Unexpected DWAB DC count.";
            return false;
        }

        work.dc_base = static_cast<uint32_t>(total_dc_values);
        work.ac_base = static_cast<uint32_t>(total_ac_values);
        work.meta_base = static_cast<uint32_t>(total_meta_values);
        chunk_dc_bases.push_back(work.dc_base);
        chunk_ac_bases.push_back(work.ac_base);
        chunk_ac_meta_bases.push_back(work.meta_base);
        chunk_plane_blocks.push_back(work.plane_blocks);
        total_ac_values += static_cast<size_t>(work.ac_value_count);
        total_dc_values += work.component_blocks;
        total_meta_values += work.component_blocks;
    }
    const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
    out_frame.width = width;
    out_frame.height = height;
    if (!gpu_only_bench)
        out_frame.rgba_half.resize(pixel_count * 4);

    const size_t dc_bytes = total_dc_values * sizeof(uint16_t);
    const size_t ac_bytes = total_ac_values * sizeof(uint16_t);
    const size_t offsets_bytes = total_meta_values * sizeof(uint32_t);
    const size_t counts_bytes = total_meta_values * sizeof(uint32_t);
    const size_t chunk_bases_bytes = chunk_dc_bases.size() * sizeof(uint32_t);
    const size_t chunk_ac_bases_bytes = chunk_ac_bases.size() * sizeof(uint32_t);
    const size_t chunk_plane_blocks_bytes = chunk_plane_blocks.size() * sizeof(uint32_t);
    const size_t output_bytes = pixel_count * sizeof(ushort4);

    ac_offsets.resize(total_meta_values);
    ac_counts.resize(total_meta_values);
    if (!EnsureHostPinnedBuffer(cuda_state.host_dc, dc_bytes, error) ||
        !EnsureHostPinnedBuffer(cuda_state.host_ac, ac_bytes, error))
    {
        return false;
    }

    uint16_t* host_dc = static_cast<uint16_t*>(cuda_state.host_dc.ptr);
    uint16_t* host_ac = static_cast<uint16_t*>(cuda_state.host_ac.ptr);
    for (ChunkDecodeWork& work : chunk_work)
    {
        work.dc_dst = host_dc + work.dc_base;
        work.ac_dst = host_ac + work.ac_base;
        work.ac_offsets_dst = ac_offsets.data() + work.meta_base;
        work.ac_counts_dst = ac_counts.data() + work.meta_base;
        if (debug_dwab && work.index == 0)
        {
            std::wcerr << L"CUDA DWAB debug chunk0:"
                << L" componentBlocks=" << work.component_blocks
                << L" blocksX=" << work.blocks_x
                << L" blocksY=" << work.blocks_y
                << L" chunkHeight=" << work.chunk_height
                << L"\n";
        }
    }
    stage.host_pack_ms += MsSince(mark);

    const int chunk_threads = std::min<int>(
        chunk_count,
        std::max(1, GetEnvInt("EXR_PLAYER_CUDA_DWAB_CHUNK_THREADS", 1)));
    mark = Clock::now();
    DecodeChunks(chunk_work, chunk_threads);
    stage.chunk_wall_ms += MsSince(mark);
    for (const ChunkDecodeWork& work : chunk_work)
    {
        stage.ac_ms += work.ac_ms;
        stage.dc_ms += work.dc_ms;
        stage.meta_ms += work.meta_ms;
        if (!work.ok)
        {
            error = work.error;
            return false;
        }
    }

    if (!EnsureDeviceBuffer(cuda_state.dc, dc_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac, ac_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_offsets, offsets_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.ac_counts, counts_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_dc_bases, chunk_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_ac_bases, chunk_ac_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_ac_meta_bases, chunk_bases_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.chunk_plane_blocks, chunk_plane_blocks_bytes, error) ||
        !EnsureDeviceBuffer(cuda_state.output, output_bytes, error))
    {
        return false;
    }

    mark = Clock::now();
    const bool gpu_ac_meta = UseGpuAcMeta();
    if (!CheckCuda(cudaMemcpyAsync(cuda_state.dc.ptr, cuda_state.host_dc.ptr, dc_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync pinned dc") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.ac.ptr, cuda_state.host_ac.ptr, ac_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync pinned ac") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_dc_bases.ptr, chunk_dc_bases.data(), chunk_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync chunk dc bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_ac_bases.ptr, chunk_ac_bases.data(), chunk_ac_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync chunk ac value bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_ac_meta_bases.ptr, chunk_ac_meta_bases.data(), chunk_bases_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync chunk ac bases") ||
        !CheckCuda(cudaMemcpyAsync(cuda_state.chunk_plane_blocks.ptr, chunk_plane_blocks.data(), chunk_plane_blocks_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync chunk plane blocks"))
    {
        return false;
    }
    if (gpu_ac_meta)
    {
        DwaBuildAcMetaKernel<<<static_cast<unsigned int>(chunk_dc_bases.size()), 1, 0, cuda_state.stream>>>(
            static_cast<uint32_t>(chunk_dc_bases.size()),
            static_cast<const uint16_t*>(cuda_state.ac.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_ac_bases.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_ac_meta_bases.ptr),
            static_cast<const uint32_t*>(cuda_state.chunk_plane_blocks.ptr),
            static_cast<uint32_t*>(cuda_state.ac_offsets.ptr),
            static_cast<uint32_t*>(cuda_state.ac_counts.ptr));
        if (!CheckCuda(cudaGetLastError(), error, L"DwaBuildAcMetaKernel"))
            return false;
    }
    else if (!CheckCuda(cudaMemcpyAsync(cuda_state.ac_offsets.ptr, ac_offsets.data(), offsets_bytes, cudaMemcpyHostToDevice, cuda_state.stream), error, L"cudaMemcpyAsync ac offsets") ||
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

    const uint32_t chunk_blocks_y = static_cast<uint32_t>((scanlines_per_chunk + 7) / 8);
    if (!LaunchCompactReconstruct(
        total_plane_blocks,
        static_cast<uint32_t>(total_blocks_x),
        static_cast<uint32_t>(width),
        static_cast<uint32_t>(height),
        chunk_blocks_y,
        static_cast<const uint32_t*>(cuda_state.chunk_dc_bases.ptr),
        static_cast<const uint32_t*>(cuda_state.chunk_ac_meta_bases.ptr),
        static_cast<const uint32_t*>(cuda_state.chunk_plane_blocks.ptr),
        static_cast<const uint16_t*>(cuda_state.dc.ptr),
        static_cast<const uint16_t*>(cuda_state.ac.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_offsets.ptr),
        static_cast<const uint32_t*>(cuda_state.ac_counts.ptr),
        static_cast<const uint16_t*>(cuda_state.linear_lut.ptr),
        static_cast<ushort4*>(cuda_state.output.ptr),
        cuda_state.stream,
        false,
        error,
        L"DwaCompactReconstructKernel"))
    {
        return false;
    }
    if (timing_dwab)
    {
        if (!CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize kernel timing"))
            return false;
        stage.kernel_ms += MsSince(mark);
        mark = Clock::now();
    }

    if (gpu_only_bench)
    {
        if (!CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize gpu-only"))
            return false;
    }
    else if (!CheckCuda(cudaMemcpyAsync(out_frame.rgba_half.data(), cuda_state.output.ptr, output_bytes, cudaMemcpyDeviceToHost, cuda_state.stream), error, L"cudaMemcpyAsync output") ||
             !CheckCuda(cudaStreamSynchronize(cuda_state.stream), error, L"cudaStreamSynchronize"))
    {
        return false;
    }
    if (timing_dwab && !gpu_only_bench)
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
            << L" chunkWall=" << stage.chunk_wall_ms
            << L" misc=" << stage.host_pack_ms
            << L" h2d=" << stage.upload_ms
            << L" kernel=" << stage.kernel_ms
            << L" d2h=" << stage.download_ms
            << L"\n";
    }
    return true;
}
