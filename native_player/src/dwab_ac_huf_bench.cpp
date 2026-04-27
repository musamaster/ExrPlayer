#include "sequence_probe.h"

#include <OpenEXR/openexr_attr.h>
#include <OpenEXR/openexr_chunkio.h>
#include <OpenEXR/openexr_context.h>
#include <OpenEXR/openexr_errors.h>
#include <OpenEXR/openexr_part.h>

extern "C" {
#include "internal_huf.h"
}

#include <windows.h>

#include <libdeflate.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <unordered_set>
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
    int workers = 0;
    bool preload = true;
    bool dc_zip = false;
    bool scan_ac = false;
};

struct DwaChunkSections
{
    uint64_t counters[NUM_SIZES_SINGLE] {};
    const uint8_t* ac = nullptr;
    const uint8_t* dc = nullptr;
};

struct AcChunk
{
    std::vector<uint8_t> compressed;
    uint64_t output_count = 0;
    uint64_t block_count = 0;
};

struct ThreadScratch
{
    std::vector<uint16_t> out;
    std::vector<uint8_t> spare;
};

Options ParseArgs(int argc, wchar_t** argv)
{
    Options opts;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--limit" && i + 1 < argc)
            opts.limit = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--workers" && i + 1 < argc)
            opts.workers = std::max(1, _wtoi(argv[++i]));
        else if (arg == L"--stream")
            opts.preload = false;
        else if (arg == L"--dc")
            opts.dc_zip = true;
        else if (arg == L"--scan-ac")
            opts.scan_ac = true;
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

bool LoadAcChunks(
    const SequenceProbeResult& probe,
    int frame_count,
    bool dc_zip,
    std::vector<AcChunk>& chunks,
    double& read_ms)
{
    std::vector<uint8_t> packed;
    for (int frame_index = 0; frame_index < frame_count; ++frame_index)
    {
        exr_context_t ctxt = nullptr;
        exr_context_initializer_t ctxtinit = EXR_DEFAULT_CONTEXT_INITIALIZER;
        exr_result_t rv = exr_start_read(&ctxt, probe.files[static_cast<size_t>(frame_index)].string().c_str(), &ctxtinit);
        if (rv != EXR_ERR_SUCCESS)
        {
            std::wcerr << L"exr_start_read failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
            return false;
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
            return false;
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
                return false;
            }

            packed.resize(static_cast<size_t>(cinfo.packed_size));
            const auto read_started = std::chrono::high_resolution_clock::now();
            rv = exr_read_chunk(ctxt, 0, &cinfo, packed.data());
            const auto read_ended = std::chrono::high_resolution_clock::now();
            read_ms += std::chrono::duration<double, std::milli>(read_ended - read_started).count();
            if (rv != EXR_ERR_SUCCESS)
            {
                std::wcerr << L"chunk read failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
                exr_finish(&ctxt);
                return false;
            }

            DwaChunkSections sections;
            if (!ParseDwaSections(packed.data(), packed.size(), sections))
            {
                std::wcerr << L"DWAB parse failed at frame " << frame_index << L" chunk " << chunk << L"\n";
                exr_finish(&ctxt);
                return false;
            }

            AcChunk ac;
            ac.output_count = dc_zip ? sections.counters[DC_UNCOMPRESSED_COUNT] : sections.counters[AC_UNCOMPRESSED_COUNT];
            ac.block_count = sections.counters[DC_UNCOMPRESSED_COUNT];
            const size_t compressed_size = static_cast<size_t>(
                dc_zip ? sections.counters[DC_COMPRESSED_SIZE] : sections.counters[AC_COMPRESSED_SIZE]);
            const uint8_t* compressed = dc_zip ? sections.dc : sections.ac;
            ac.compressed.assign(compressed, compressed + compressed_size);
            chunks.emplace_back(std::move(ac));
        }

        exr_finish(&ctxt);
    }
    return true;
}

bool DecompressAcChunk(
    const AcChunk& chunk,
    ThreadScratch& scratch,
    libdeflate_decompressor* dc_decompressor,
    bool dc_zip,
    bool scan_ac,
    uint64_t& checksum)
{
    scratch.out.resize(static_cast<size_t>(chunk.output_count));

    if (dc_zip)
    {
        size_t actual_in = 0;
        size_t actual_out = 0;
        const libdeflate_result res = libdeflate_zlib_decompress_ex(
            dc_decompressor,
            chunk.compressed.data(),
            chunk.compressed.size(),
            scratch.out.data(),
            scratch.out.size() * sizeof(uint16_t),
            &actual_in,
            &actual_out);
        if (res != LIBDEFLATE_SUCCESS || actual_in != chunk.compressed.size())
        {
            std::wcerr << L"libdeflate_zlib_decompress_ex failed: " << static_cast<int>(res) << L"\n";
            return false;
        }
    }
    else
    {
        const uint64_t spare_bytes = internal_exr_huf_decompress_spare_bytes();
        if (scratch.spare.size() != spare_bytes)
            scratch.spare.resize(static_cast<size_t>(spare_bytes));

        const exr_result_t rv = internal_huf_decompress(
            nullptr,
            chunk.compressed.data(),
            static_cast<uint64_t>(chunk.compressed.size()),
            scratch.out.data(),
            chunk.output_count,
            scratch.spare.data(),
            spare_bytes);
        if (rv != EXR_ERR_SUCCESS)
        {
            std::wcerr << L"internal_huf_decompress failed: " << Widen(exr_get_default_error_message(rv)) << L"\n";
            return false;
        }
    }

    if (!scratch.out.empty())
    {
        if (scan_ac && !dc_zip && chunk.block_count > 0)
        {
            const uint16_t* values = scratch.out.data();
            const uint16_t* end = values + scratch.out.size();
            uint64_t scan_checksum = 0;
            for (uint64_t block = 0; block < chunk.block_count; ++block)
            {
                int dct_comp = 1;
                int last_non_zero = 0;
                while (dct_comp < 64)
                {
                    if (values >= end)
                        return false;
                    const uint16_t val = *values++;
                    if ((val & 0xff00u) == 0xff00u)
                    {
                        const int count = val & 0xffu;
                        dct_comp += (count == 0) ? 64 : count;
                    }
                    else
                    {
                        last_non_zero = dct_comp;
                        ++dct_comp;
                    }
                }
                scan_checksum += static_cast<uint64_t>(last_non_zero);
            }
            checksum += scan_checksum;
        }
        checksum += scratch.out.front();
        checksum += scratch.out[scratch.out.size() / 2];
        checksum += scratch.out.back();
    }
    return true;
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
    const unsigned int hw = std::thread::hardware_concurrency();
    const int workers = opts.workers > 0
        ? opts.workers
        : std::max(1u, std::min(16u, hw > 0 ? hw / 2 : 8u));

    std::vector<AcChunk> chunks;
    chunks.reserve(static_cast<size_t>(frame_count) * 12u);
    double read_ms = 0.0;
    const auto load_started = std::chrono::high_resolution_clock::now();
    if (!LoadAcChunks(probe, frame_count, opts.dc_zip, chunks, read_ms))
        return 3;
    const auto load_ended = std::chrono::high_resolution_clock::now();
    const double load_ms = std::chrono::duration<double, std::milli>(load_ended - load_started).count();

    uint64_t compressed_bytes = 0;
    uint64_t output_elems = 0;
    uint64_t huf_table_bytes = 0;
    std::unordered_set<uint64_t> huf_table_hashes;
    for (const auto& chunk : chunks)
    {
        compressed_bytes += static_cast<uint64_t>(chunk.compressed.size());
        output_elems += chunk.output_count;
        if (!opts.dc_zip && chunk.compressed.size() >= 20)
        {
            const auto read32 = [](const uint8_t* data) -> uint32_t {
                return static_cast<uint32_t>(data[0]) |
                    (static_cast<uint32_t>(data[1]) << 8) |
                    (static_cast<uint32_t>(data[2]) << 16) |
                    (static_cast<uint32_t>(data[3]) << 24);
            };
            const uint32_t table_len = read32(chunk.compressed.data() + 8);
            if (20u + table_len <= chunk.compressed.size())
            {
                huf_table_bytes += table_len;
                uint64_t hash = 1469598103934665603ull;
                for (uint32_t i = 0; i < table_len; ++i)
                {
                    hash ^= chunk.compressed[20u + i];
                    hash *= 1099511628211ull;
                }
                huf_table_hashes.insert(hash);
            }
        }
    }

    std::wcout << (opts.dc_zip ? L"DWAB DC ZIP bench\n" : L"DWAB AC Huffman bench\n");
    std::wcout << L"Frames: " << frame_count << L"/" << probe.files.size()
        << L" chunks: " << chunks.size()
        << L" workers: " << workers
        << L" size: " << probe.first_frame.width << L"x" << probe.first_frame.height << L"\n";
    std::wcout << std::fixed << std::setprecision(2)
        << L"Loaded " << (opts.dc_zip ? L"DC" : L"AC") << L": "
        << (static_cast<double>(compressed_bytes) / (1024.0 * 1024.0)) << L" MB compressed, "
        << (static_cast<double>(output_elems * sizeof(uint16_t)) / (1024.0 * 1024.0)) << L" MB expanded"
        << L"  load " << load_ms << L" ms"
        << L"  raw read " << read_ms << L" ms\n";
    if (!opts.dc_zip)
    {
        std::wcout << L"AC table bytes: "
            << (static_cast<double>(huf_table_bytes) / (1024.0 * 1024.0)) << L" MB"
            << L"  unique table hashes: " << huf_table_hashes.size()
            << L"/" << chunks.size() << L"\n";
    }

    std::atomic<size_t> next { 0 };
    std::atomic<int> failures { 0 };
    std::atomic<uint64_t> checksum { 0 };
    const auto decode_started = std::chrono::high_resolution_clock::now();
    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(workers));
    for (int worker = 0; worker < workers; ++worker)
    {
        threads.emplace_back([&] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            ThreadScratch scratch;
            libdeflate_decompressor* dc_decompressor = opts.dc_zip ? libdeflate_alloc_decompressor() : nullptr;
            if (opts.dc_zip && !dc_decompressor)
            {
                ++failures;
                return;
            }
            uint64_t local_checksum = 0;
            for (;;)
            {
                const size_t index = next.fetch_add(1);
                if (index >= chunks.size())
                    break;
                if (!DecompressAcChunk(chunks[index], scratch, dc_decompressor, opts.dc_zip, opts.scan_ac, local_checksum))
                    ++failures;
            }
            if (dc_decompressor)
                libdeflate_free_decompressor(dc_decompressor);
            checksum.fetch_add(local_checksum);
        });
    }
    for (auto& thread : threads)
        thread.join();
    const auto decode_ended = std::chrono::high_resolution_clock::now();
    const double decode_ms = std::chrono::duration<double, std::milli>(decode_ended - decode_started).count();

    std::wcout << std::fixed << std::setprecision(2)
        << (opts.dc_zip ? L"DC zip decode: " : L"AC huf decode: ") << decode_ms << L" ms, "
        << (static_cast<double>(frame_count) * 1000.0 / std::max(1.0, decode_ms)) << L" fps equivalent, "
        << (static_cast<double>(output_elems) / 1000000.0 / std::max(0.001, decode_ms / 1000.0)) << L" M elems/sec\n";
    std::wcout << L"Checksum: " << checksum.load() << L" failures: " << failures.load() << L"\n";
    return failures.load() == 0 ? 0 : 1;
}
