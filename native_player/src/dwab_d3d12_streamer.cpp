#include <exr_decoder/cuda_dwab_decoder.h>
#include "d3d12_shared_ring.h"
#include "dwab_stream_protocol.h"
#include "dwab_stream_sizing.h"
#include "sequence_probe.h"

#include <windows.h>
#include <mmsystem.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
enum FrameState : uint8_t { Missing = 0, Preparing = 1, Prepared = 2, Uploading = 3, Resident = 4, Encoding = 6 };
constexpr uint8_t RamCached = 5;
constexpr int kReservedSlot = -2;
constexpr int kRingSlots = static_cast<int>(dwab_stream::kMaxSlots);
constexpr int kDefaultPrepareSlots = 128;
constexpr int kDefaultPrepareWorkers = 4;
constexpr int kPlaybackPrepareLead = 96;
constexpr int kDirectStorageDdsUploadBatch = 2;
constexpr uint64_t kDefaultResidentBudgetPercent = 90;
constexpr uint64_t kDefaultRamCacheBudgetPercent = 50;
constexpr uint64_t kScratchReserveBytes = 768ull * dwab_stream_sizing::kMiB;

int DefaultChunkThreads()
{
    const unsigned int hw_threads = std::thread::hardware_concurrency();
    return std::clamp<int>(hw_threads > 0 ? static_cast<int>(hw_threads) : 24, 24, 48);
}

struct State
{
    SequenceProbeResult probe;
    D3D12SharedTextureRing ring;
    D3D12SharedTextureRing ram_encoder;
    std::vector<uint8_t> states;
    std::vector<int> frame_to_slot;
    std::vector<int> slot_to_frame;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> prepared;
    std::vector<int> prepared_slot;
    std::vector<uint64_t> prepared_ram_bytes;
    std::vector<std::shared_ptr<std::vector<uint8_t>>> final_bc6_payloads;
    std::vector<uint64_t> final_bc6_bytes;
    std::vector<std::chrono::high_resolution_clock::time_point> prepared_ready_time;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> slots;
    std::vector<int> free_slots;
    std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable free_cv;
    std::atomic<bool> stop { false };
    std::atomic<int> prepares { 0 };
    std::atomic<int> uploads { 0 };
    std::atomic<int> current { 0 };
    std::atomic<double> last_prepare_ms { 0.0 };
    HANDLE shared_mapping = nullptr;
    dwab_stream::SharedState* shared = nullptr;
    ComPtr<ID3D12Fence> player_present_fence;
    std::wstring player_present_fence_name;
    int upload_cursor = 0;
    std::filesystem::path trace_log_path;
    std::ofstream trace_log;
    std::mutex trace_mutex;
    int active_window_slots = 0;
    int prepare_slots = kDefaultPrepareSlots;
    int prepare_workers = kDefaultPrepareWorkers;
    int prepare_ahead_frames = 0;
    int chunk_threads = DefaultChunkThreads();
    int benchmark_start_frame = 0;
    DWORD parent_pid = 0;
    HANDLE parent_process = nullptr;
    std::wstring stream_name_override;
    D3D12SharedTextureRing::OutputFormat output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
    int bc6_quality = 1;
    uint64_t resident_budget_percent = kDefaultResidentBudgetPercent;
    bool hybrid_cache_enabled = true;
    bool final_bc6_cache_enabled = false;
    bool disk_bc6_cache_enabled = false;
    bool direct_storage_dds_enabled = false;
    std::filesystem::path disk_bc6_cache_dir;
    std::atomic<int> disk_cache_hits { 0 };
    std::atomic<int> disk_cache_writes { 0 };
    int ram_cache_window_frames = 0;
    uint64_t ram_cache_budget_percent = kDefaultRamCacheBudgetPercent;
    uint64_t ram_cache_budget_bytes = 0;
    uint64_t ram_cache_bytes = 0;
};

State g;
using Clock = std::chrono::high_resolution_clock;

double MsBetween(Clock::time_point start, Clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

int WrapFrame(int frame)
{
    const int total = static_cast<int>(g.probe.files.size());
    if (total <= 0)
        return 0;
    const int wrapped = frame % total;
    return wrapped < 0 ? wrapped + total : wrapped;
}

int ForwardDistance(int from_frame, int to_frame);

dwab_stream::TextureFormat ProtocolTextureFormatForOutput(D3D12SharedTextureRing::OutputFormat format)
{
    return format == D3D12SharedTextureRing::OutputFormat::Bc6u
        ? dwab_stream::TextureFormat::Bc6u
        : dwab_stream::TextureFormat::Rgba16Float;
}

uint64_t QueryAvailableResidentBudgetBytes()
{
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))))
        return 0;

    ComPtr<IDXGIAdapter1> chosen;
    for (UINT index = 0;; ++index)
    {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT hr = factory->EnumAdapters1(index, adapter.GetAddressOf());
        if (hr == DXGI_ERROR_NOT_FOUND)
            break;
        if (FAILED(hr))
            continue;
        DXGI_ADAPTER_DESC1 desc {};
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;
        chosen = adapter;
        break;
    }

    ComPtr<IDXGIAdapter3> adapter3;
    if (!chosen || FAILED(chosen.As(&adapter3)))
        return 0;

    DXGI_QUERY_VIDEO_MEMORY_INFO info {};
    if (FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        return 0;

    if (info.Budget <= info.CurrentUsage)
        return 0;

    const uint64_t available_bytes = info.Budget - info.CurrentUsage;
    const uint64_t scratch_reserve = std::min<uint64_t>(kScratchReserveBytes, available_bytes / 4ull);
    if (available_bytes <= scratch_reserve)
        return std::max<uint64_t>(128ull * dwab_stream_sizing::kMiB, available_bytes / 2ull);

    const uint64_t usable_available = available_bytes - scratch_reserve;
    return (usable_available * std::clamp<uint64_t>(g.resident_budget_percent, 1ull, 100ull)) / 100ull;
}

uint64_t QuerySystemRamCacheBudgetBytes()
{
    MEMORYSTATUSEX status {};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status) || status.ullAvailPhys == 0)
        return 0;

    const uint64_t reserve = std::min<uint64_t>(2ull * 1024ull * dwab_stream_sizing::kMiB, status.ullAvailPhys / 3ull);
    const uint64_t available = status.ullAvailPhys > reserve ? status.ullAvailPhys - reserve : status.ullAvailPhys / 2ull;
    return (available * std::clamp<uint64_t>(g.ram_cache_budget_percent, 1ull, 100ull)) / 100ull;
}

size_t BudgetedRingSlotCount(
    int width,
    int height,
    size_t frame_count,
    D3D12SharedTextureRing::OutputFormat format)
{
    const uint64_t frame_bytes = dwab_stream_sizing::EstimateResidentTextureBytes(
        width,
        height,
        ProtocolTextureFormatForOutput(format));
    const uint64_t budget_bytes = QueryAvailableResidentBudgetBytes();
    if (frame_bytes == 0 || budget_bytes == 0)
        return std::min<size_t>(kRingSlots, std::max<size_t>(1, frame_count));

    const uint64_t per_slot = frame_bytes + 64ull * 1024ull;
    const size_t budget_slots = static_cast<size_t>(std::max<uint64_t>(1, budget_bytes / per_slot));
    return std::min<size_t>({ static_cast<size_t>(kRingSlots), std::max<size_t>(1, frame_count), budget_slots });
}

int RequestedFrame()
{
    return g.shared ? WrapFrame(g.shared->requested_frame) : 0;
}

int ActiveWindowSize()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    const int usable_slots = std::max<int>(1, static_cast<int>(g.ring.SlotCount()) - 4);
    return std::min<int>(total, std::min<int>(usable_slots, std::max<int>(1, g.active_window_slots)));
}

int PrepareWindowSize()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    return std::min<int>(total, std::max<int>(ActiveWindowSize(), std::max<int>(1, g.prepare_ahead_frames)));
}

int RamCacheWindowSize()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    if (!g.hybrid_cache_enabled)
        return PrepareWindowSize();
    return std::min<int>(
        total,
        std::max<int>(PrepareWindowSize(), std::max<int>(1, g.ram_cache_window_frames)));
}

int PrefillWindowSize()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    if (g.direct_storage_dds_enabled && g.probe.is_dds_bc6u)
    {
        return std::min<int>(
            total,
            std::min<int>(
                ActiveWindowSize(),
                dwab_stream_sizing::kDirectStorageDdsWarmupFrames));
    }
    return ActiveWindowSize();
}

bool ProducerPausedLocked()
{
    return g.shared &&
        (g.shared->request_flags & dwab_stream::kRequestFlagProducerPaused) != 0 &&
        g.uploads.load() >= PrefillWindowSize();
}

int PreparedLeadLocked()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    const int start = RequestedFrame();
    const int window = PrepareWindowSize();
    int lead = 0;
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        const uint8_t state = g.states[static_cast<size_t>(frame)];
        if (state != Prepared && state != Encoding && state != Uploading && state != Resident && state != RamCached)
            break;
        ++lead;
    }
    return lead;
}

uint64_t PreparedFramePageableBytes(const CudaDwabPreparedFrame& frame)
{
    return sizeof(CudaDwabPreparedFrame) +
        frame.DcCount() * sizeof(uint16_t) +
        frame.AcCount() * sizeof(uint16_t) +
        frame.ac_offsets.size() * sizeof(uint32_t) +
        frame.ac_counts.size() * sizeof(uint32_t) +
        frame.chunk_dc_bases.size() * sizeof(uint32_t) +
        frame.chunk_ac_bases.size() * sizeof(uint32_t) +
        frame.chunk_ac_meta_bases.size() * sizeof(uint32_t) +
        frame.chunk_plane_blocks.size() * sizeof(uint32_t);
}

std::shared_ptr<CudaDwabPreparedFrame> ClonePreparedFramePageable(const CudaDwabPreparedFrame& source)
{
    auto clone = std::make_shared<CudaDwabPreparedFrame>();
    clone->width = source.width;
    clone->height = source.height;
    clone->scanlines_per_chunk = source.scanlines_per_chunk;
    clone->total_blocks_x = source.total_blocks_x;
    clone->total_blocks_y = source.total_blocks_y;
    clone->prepare_ms = source.prepare_ms;
    clone->read_ms = source.read_ms;
    clone->cpu_decode_ms = source.cpu_decode_ms;
    clone->ac_huffman_ms = source.ac_huffman_ms;
    clone->dc_decode_ms = source.dc_decode_ms;
    clone->ac_meta_ms = source.ac_meta_ms;
    clone->dc.assign(source.DcData(), source.DcData() + source.DcCount());
    clone->ac.assign(source.AcData(), source.AcData() + source.AcCount());
    clone->ac_offsets = source.ac_offsets;
    clone->ac_counts = source.ac_counts;
    clone->chunk_dc_bases = source.chunk_dc_bases;
    clone->chunk_ac_bases = source.chunk_ac_bases;
    clone->chunk_ac_meta_bases = source.chunk_ac_meta_bases;
    clone->chunk_plane_blocks = source.chunk_plane_blocks;
    return clone;
}

int RamCachedCountLocked()
{
    return static_cast<int>(std::count(g.states.begin(), g.states.end(), RamCached));
}

bool HasFinalBc6PayloadLocked(int frame_index)
{
    return frame_index >= 0 &&
        frame_index < static_cast<int>(g.final_bc6_payloads.size()) &&
        g.final_bc6_payloads[static_cast<size_t>(frame_index)] &&
        !g.final_bc6_payloads[static_cast<size_t>(frame_index)]->empty();
}

int RamCachedLeadLocked()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;

    const int start = RequestedFrame();
    const int begin = std::min<int>(ActiveWindowSize(), total);
    const int end = RamCacheWindowSize();
    int lead = 0;
    for (int offset = begin; offset < end; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        const size_t index = static_cast<size_t>(frame);
        if (g.states[index] == Resident || HasFinalBc6PayloadLocked(frame))
            ++lead;
        else
            break;
    }
    return lead;
}

void DropRamCachedFrameLocked(int frame_index)
{
    if (frame_index < 0 || frame_index >= static_cast<int>(g.states.size()))
        return;
    const size_t index = static_cast<size_t>(frame_index);
    if (!HasFinalBc6PayloadLocked(frame_index) && g.states[index] != RamCached)
        return;
    if (index < g.final_bc6_bytes.size())
    {
        g.ram_cache_bytes -= std::min(g.ram_cache_bytes, g.final_bc6_bytes[index]);
        g.final_bc6_bytes[index] = 0;
    }
    if (index < g.final_bc6_payloads.size())
        g.final_bc6_payloads[index].reset();
    if (g.states[index] == RamCached)
        g.states[index] = Missing;
}

void EvictRamCacheLocked(uint64_t needed_bytes = 0)
{
    if (!g.hybrid_cache_enabled)
        return;

    const int total = static_cast<int>(g.states.size());
    const int start = RequestedFrame();
    const int window = RamCacheWindowSize();
    for (int frame = 0; frame < total; ++frame)
    {
        if (HasFinalBc6PayloadLocked(frame) &&
            ForwardDistance(start, frame) >= window)
        {
            DropRamCachedFrameLocked(frame);
        }
    }

    while (g.ram_cache_budget_bytes > 0 &&
           g.ram_cache_bytes + needed_bytes > g.ram_cache_budget_bytes)
    {
        int victim = -1;
        int farthest = -1;
        for (int frame = 0; frame < total; ++frame)
        {
            if (!HasFinalBc6PayloadLocked(frame))
                continue;
            const int distance = ForwardDistance(start, frame);
            if (distance > farthest)
            {
                farthest = distance;
                victim = frame;
            }
        }
        if (victim < 0)
            break;
        DropRamCachedFrameLocked(victim);
    }
}

bool StoreFinalBc6PayloadLocked(
    int frame_index,
    const std::shared_ptr<std::vector<uint8_t>>& payload,
    bool mark_ram_cached)
{
    if (frame_index < 0 ||
        frame_index >= static_cast<int>(g.final_bc6_payloads.size()) ||
        !payload ||
        payload->empty())
    {
        return false;
    }

    const size_t index = static_cast<size_t>(frame_index);
    if (g.final_bc6_bytes[index] > 0)
    {
        g.ram_cache_bytes -= std::min(g.ram_cache_bytes, g.final_bc6_bytes[index]);
        g.final_bc6_bytes[index] = 0;
    }
    g.final_bc6_payloads[index].reset();

    const uint64_t payload_bytes = static_cast<uint64_t>(payload->size());
    EvictRamCacheLocked(payload_bytes);
    if (g.ram_cache_budget_bytes != 0 &&
        g.ram_cache_bytes + payload_bytes > g.ram_cache_budget_bytes)
    {
        return false;
    }

    g.final_bc6_payloads[index] = payload;
    g.final_bc6_bytes[index] = payload_bytes;
    g.ram_cache_bytes += payload_bytes;
    if (mark_ram_cached)
        g.states[index] = RamCached;
    return true;
}

bool UploadPermitRequiredLocked()
{
    return g.shared && g.uploads.load() >= PrefillWindowSize();
}

bool TryConsumeUploadPermitLocked()
{
    if (!UploadPermitRequiredLocked())
        return true;
    const uint64_t permit = g.shared->upload_permit_serial;
    if (permit == g.shared->upload_consumed_serial)
        return false;
    ++g.shared->upload_consumed_serial;
    return true;
}

dwab_stream::TextureFormat ProtocolTextureFormat()
{
    return ProtocolTextureFormatForOutput(g.output_format);
}

const wchar_t* OutputFormatName()
{
    return g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u ? L"bc6u" : L"rgba16f";
}

int ParseBc6Quality(const std::wstring& value)
{
    std::wstring lower = value;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    if (lower == L"fast" || lower == L"0")
        return 0;
    if (lower == L"normal" || lower == L"high" || lower == L"quality" || lower == L"1")
        return 1;
    return std::clamp(_wtoi(lower.c_str()), 0, 1);
}

const wchar_t* Bc6QualityName()
{
    return g.bc6_quality <= 0 ? L"fast" : L"normal";
}

constexpr uint32_t kDiskBc6Magic = 0x36434244u; // DBC6
constexpr uint32_t kDiskBc6Version = 1;
constexpr uint32_t kDiskBc6FormatBc6u = 1;

struct DiskBc6Header
{
    uint32_t magic = kDiskBc6Magic;
    uint32_t version = kDiskBc6Version;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = kDiskBc6FormatBc6u;
    uint32_t quality = 0;
    uint64_t source_size = 0;
    int64_t source_mtime = 0;
    uint64_t payload_bytes = 0;
};

bool SourceStamp(int frame_index, uint64_t& out_size, int64_t& out_mtime)
{
    if (frame_index < 0 || frame_index >= static_cast<int>(g.probe.files.size()))
        return false;
    std::error_code ec;
    const auto& path = g.probe.files[static_cast<size_t>(frame_index)];
    const uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec)
        return false;
    const auto mtime = std::filesystem::last_write_time(path, ec);
    if (ec)
        return false;
    out_size = static_cast<uint64_t>(size);
    out_mtime = static_cast<int64_t>(mtime.time_since_epoch().count());
    return true;
}

std::filesystem::path DiskBc6PayloadPath(int frame_index)
{
    return g.disk_bc6_cache_dir / (std::to_wstring(frame_index) + L".bc6u");
}

std::shared_ptr<std::vector<uint8_t>> LoadDiskBc6Payload(int frame_index)
{
    if (!g.disk_bc6_cache_enabled ||
        g.output_format != D3D12SharedTextureRing::OutputFormat::Bc6u ||
        g.disk_bc6_cache_dir.empty())
        return {};

    uint64_t source_size = 0;
    int64_t source_mtime = 0;
    if (!SourceStamp(frame_index, source_size, source_mtime))
        return {};

    const std::filesystem::path path = DiskBc6PayloadPath(frame_index);
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return {};

    DiskBc6Header header {};
    input.read(reinterpret_cast<char*>(&header), sizeof(header));
    const uint64_t expected_bytes = g.ring.Bc6PayloadBytes();
    if (!input ||
        header.magic != kDiskBc6Magic ||
        header.version != kDiskBc6Version ||
        header.width != static_cast<uint32_t>(g.probe.first_frame.width) ||
        header.height != static_cast<uint32_t>(g.probe.first_frame.height) ||
        header.format != kDiskBc6FormatBc6u ||
        header.quality != static_cast<uint32_t>(std::max(0, g.bc6_quality)) ||
        header.source_size != source_size ||
        header.source_mtime != source_mtime ||
        header.payload_bytes == 0 ||
        header.payload_bytes != expected_bytes ||
        header.payload_bytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
    {
        return {};
    }

    auto payload = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(header.payload_bytes));
    input.read(reinterpret_cast<char*>(payload->data()), static_cast<std::streamsize>(payload->size()));
    if (!input)
        return {};
    ++g.disk_cache_hits;
    return payload;
}

void SaveDiskBc6Payload(int frame_index, const std::vector<uint8_t>& payload)
{
    if (!g.disk_bc6_cache_enabled ||
        g.output_format != D3D12SharedTextureRing::OutputFormat::Bc6u ||
        g.disk_bc6_cache_dir.empty() ||
        payload.empty())
        return;

    uint64_t source_size = 0;
    int64_t source_mtime = 0;
    if (!SourceStamp(frame_index, source_size, source_mtime))
        return;

    std::error_code ec;
    std::filesystem::create_directories(g.disk_bc6_cache_dir, ec);
    if (ec)
        return;

    DiskBc6Header header {};
    header.width = static_cast<uint32_t>(g.probe.first_frame.width);
    header.height = static_cast<uint32_t>(g.probe.first_frame.height);
    header.quality = static_cast<uint32_t>(std::max(0, g.bc6_quality));
    header.source_size = source_size;
    header.source_mtime = source_mtime;
    header.payload_bytes = static_cast<uint64_t>(payload.size());

    const std::filesystem::path path = DiskBc6PayloadPath(frame_index);
    const std::filesystem::path temp_path = path.wstring() + L".tmp";
    {
        std::ofstream output(temp_path, std::ios::binary | std::ios::trunc);
        if (!output)
            return;
        output.write(reinterpret_cast<const char*>(&header), sizeof(header));
        output.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        if (!output)
            return;
    }
    std::filesystem::remove(path, ec);
    ec.clear();
    std::filesystem::rename(temp_path, path, ec);
    if (!ec)
        ++g.disk_cache_writes;
}

uint32_t AlignUploadPitch256(uint32_t value)
{
    return (value + 255u) & ~255u;
}

std::shared_ptr<std::vector<uint8_t>> LoadDdsBc6Payload(int frame_index)
{
    if (!g.probe.is_dds_bc6u ||
        g.output_format != D3D12SharedTextureRing::OutputFormat::Bc6u ||
        frame_index < 0 ||
        frame_index >= static_cast<int>(g.probe.files.size()))
    {
        return {};
    }

    const int width = g.probe.first_frame.width;
    const int height = g.probe.first_frame.height;
    const uint32_t blocks_wide = static_cast<uint32_t>((std::max(width, 1) + 3) / 4);
    const uint32_t blocks_high = static_cast<uint32_t>((std::max(height, 1) + 3) / 4);
    const uint32_t dds_row_pitch = blocks_wide * 16u;
    const uint32_t upload_row_pitch = AlignUploadPitch256(dds_row_pitch);
    const uint64_t tight_bytes = static_cast<uint64_t>(dds_row_pitch) * blocks_high;
    const uint64_t upload_bytes = static_cast<uint64_t>(upload_row_pitch) * blocks_high;
    const uint64_t expected_upload_bytes = g.ring.Bc6PayloadBytes();
    if (expected_upload_bytes == 0 || upload_bytes != expected_upload_bytes)
    {
        return {};
    }

    const auto& path = g.probe.files[static_cast<size_t>(frame_index)];
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return {};

    const uint64_t payload_offset = g.probe.first_frame.payload_offset;
    input.seekg(static_cast<std::streamoff>(payload_offset), std::ios::beg);
    if (!input)
        return {};

    auto payload = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(upload_bytes), 0);
    if (dds_row_pitch == upload_row_pitch)
    {
        input.read(reinterpret_cast<char*>(payload->data()), static_cast<std::streamsize>(tight_bytes));
        if (!input)
            return {};
    }
    else
    {
        for (uint32_t row = 0; row < blocks_high; ++row)
        {
            uint8_t* dst = payload->data() + static_cast<size_t>(row) * upload_row_pitch;
            input.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(dds_row_pitch));
            if (!input)
                return {};
        }
    }
    return payload;
}

int ForwardDistance(int from_frame, int to_frame)
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    return (WrapFrame(to_frame) - WrapFrame(from_frame) + total) % total;
}

bool IsFrameInActiveWindow(int frame_index)
{
    const int window = ActiveWindowSize();
    return frame_index >= 0 && window > 0 && ForwardDistance(RequestedFrame(), frame_index) < window;
}

bool EnsurePlayerPresentFenceOpenLocked()
{
    if (!g.shared || !g.shared->present_fence_name[0])
        return false;

    const std::wstring fence_name(g.shared->present_fence_name);
    if (g.player_present_fence && g.player_present_fence_name == fence_name)
        return true;

    ComPtr<ID3D12Fence> fence;
    std::wstring error;
    if (!g.ring.OpenSharedFenceByName(fence_name, fence, error))
        return false;

    g.player_present_fence = fence;
    g.player_present_fence_name = fence_name;
    std::wcerr << L"opened player present fence " << fence_name << L"\n";
    return true;
}

bool IsUploadSlotInUseByPlayerGpuLocked(size_t slot)
{
    if (!g.shared || slot >= dwab_stream::kMaxSlots || !EnsurePlayerPresentFenceOpenLocked())
        return false;

    const uint64_t fence_value = g.shared->slot_present_fence_values[slot];
    return fence_value != 0 && g.player_present_fence->GetCompletedValue() < fence_value;
}

bool IsUploadSlotProtected(size_t slot)
{
    if (!g.shared)
        return false;
    if (IsUploadSlotInUseByPlayerGpuLocked(slot))
        return true;
    for (uint32_t i = 0; i < dwab_stream::kProtectedSlots; ++i)
    {
        if (g.shared->protected_slots[i] == static_cast<int32_t>(slot))
            return true;
    }
    return false;
}

int AcquireUploadSlotLocked(int frame_index)
{
    if (frame_index >= 0 && frame_index < static_cast<int>(g.frame_to_slot.size()))
    {
        const int existing = g.frame_to_slot[static_cast<size_t>(frame_index)];
        if (existing >= 0 && existing < static_cast<int>(g.slot_to_frame.size()))
            return existing;
    }

    for (size_t slot = 0; slot < g.slot_to_frame.size(); ++slot)
    {
        if (IsUploadSlotProtected(slot))
            continue;
        if (g.slot_to_frame[slot] == -1)
        {
            g.slot_to_frame[slot] = kReservedSlot;
            return static_cast<int>(slot);
        }
    }

    for (size_t slot = 0; slot < g.slot_to_frame.size(); ++slot)
    {
        if (IsUploadSlotProtected(slot))
            continue;
        const int old_frame = g.slot_to_frame[slot];
        if (old_frame < 0 || IsFrameInActiveWindow(old_frame))
            continue;

        if (old_frame < static_cast<int>(g.frame_to_slot.size()))
        {
            g.frame_to_slot[static_cast<size_t>(old_frame)] = -1;
            if (g.states[static_cast<size_t>(old_frame)] == Resident)
                g.states[static_cast<size_t>(old_frame)] = Missing;
        }
        g.slot_to_frame[slot] = kReservedSlot;
        return static_cast<int>(slot);
    }

    return -1;
}

std::wstring MakeStreamName(const std::filesystem::path& folder)
{
    if (!g.stream_name_override.empty())
        return g.stream_name_override;

    std::wstring name = folder.filename().wstring();
    if (name.empty())
        name = L"default";
    for (wchar_t& ch : name)
    {
        if (!std::iswalnum(ch))
            ch = L'_';
    }
    return L"Local\\DwabStreamD3D12_v2_" + name;
}

void CopyWideTruncated(wchar_t* dst, size_t capacity, const std::wstring& src)
{
    if (!dst || capacity == 0)
        return;
    const size_t count = std::min(capacity - 1, src.size());
    wmemcpy(dst, src.c_str(), count);
    dst[count] = L'\0';
}

bool InitShared(const std::wstring& name, const std::filesystem::path& folder, std::wstring& error)
{
    SECURITY_DESCRIPTOR sd {};
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE);
    SECURITY_ATTRIBUTES sa {};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = &sd;
    sa.bInheritHandle = FALSE;

    g.shared_mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        &sa,
        PAGE_READWRITE,
        0,
        static_cast<DWORD>(sizeof(dwab_stream::SharedState)),
        name.c_str());
    if (!g.shared_mapping)
    {
        error = L"CreateFileMappingW failed.";
        return false;
    }
    g.shared = static_cast<dwab_stream::SharedState*>(
        MapViewOfFile(g.shared_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(dwab_stream::SharedState)));
    if (!g.shared)
    {
        error = L"MapViewOfFile failed.";
        CloseHandle(g.shared_mapping);
        g.shared_mapping = nullptr;
        return false;
    }
    *g.shared = dwab_stream::SharedState {};
    g.shared->width = static_cast<uint32_t>(g.probe.first_frame.width);
    g.shared->height = static_cast<uint32_t>(g.probe.first_frame.height);
    g.shared->display_width = static_cast<uint32_t>(
        g.probe.first_frame.display_width > 0 ? g.probe.first_frame.display_width : g.probe.first_frame.width);
    g.shared->display_height = static_cast<uint32_t>(
        g.probe.first_frame.display_height > 0 ? g.probe.first_frame.display_height : g.probe.first_frame.height);
    g.shared->frame_count = static_cast<uint32_t>(g.probe.files.size());
    g.shared->slot_count = static_cast<uint32_t>(std::min<size_t>(g.ring.SlotCount(), dwab_stream::kMaxSlots));
    g.shared->active_window = static_cast<int32_t>(std::max<int>(1, g.active_window_slots));
    g.shared->direct_gpu_textures = 3u;
    g.shared->state = static_cast<uint32_t>(dwab_stream::StreamState::Caching);
    g.shared->texture_format = static_cast<uint32_t>(ProtocolTextureFormat());
    g.shared->compression_flags = g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u
        ? (1u | (static_cast<uint32_t>(g.bc6_quality) << 8))
        : 0u;
    std::fill(std::begin(g.shared->protected_slots), std::end(g.shared->protected_slots), -1);
    CopyWideTruncated(g.shared->stream_name, dwab_stream::kMaxNameChars, name);
    CopyWideTruncated(g.shared->sequence_path, dwab_stream::kMaxPathChars, folder.wstring());
    for (size_t i = 0; i < g.ring.SlotCount() && i < dwab_stream::kMaxSlots; ++i)
    {
        CopyWideTruncated(g.shared->slots[i].shared_texture_name, dwab_stream::kMaxNameChars, g.ring.GetSlotInfo(i).shared_name);
    }
    return true;
}

void ShutdownShared()
{
    if (g.shared)
    {
        g.shared->state = static_cast<uint32_t>(dwab_stream::StreamState::Stopped);
        UnmapViewOfFile(g.shared);
        g.shared = nullptr;
    }
    if (g.shared_mapping)
    {
        CloseHandle(g.shared_mapping);
        g.shared_mapping = nullptr;
    }
}

void PublishSlot(size_t slot_index)
{
    if (!g.shared || slot_index >= g.ring.SlotCount() || slot_index >= dwab_stream::kMaxSlots)
        return;
    const auto& info = g.ring.GetSlotInfo(slot_index);
    auto& out = g.shared->slots[slot_index];
    out.frame_index = info.frame_index;
    out.ready = info.ready ? 1u : 0u;
    out.upload_serial = info.upload_serial;
    CopyWideTruncated(out.shared_texture_name, dwab_stream::kMaxNameChars, info.shared_name);
}

void PublishAllSlotsStable()
{
    if (!g.shared)
        return;
    ++g.shared->present_serial;
    MemoryBarrier();
    const size_t slot_count = std::min<size_t>(g.ring.SlotCount(), dwab_stream::kMaxSlots);
    for (size_t slot = 0; slot < slot_count; ++slot)
        PublishSlot(slot);
    g.shared->current_frame = g.current.load();
    MemoryBarrier();
    ++g.shared->present_serial;
}

void PublishSlotStable(size_t slot_index)
{
    if (!g.shared)
        return;
    ++g.shared->present_serial;
    MemoryBarrier();
    PublishSlot(slot_index);
    g.shared->current_frame = g.current.load();
    MemoryBarrier();
    ++g.shared->present_serial;
}

void PublishSlotReservedStable(size_t slot_index)
{
    if (!g.shared || slot_index >= dwab_stream::kMaxSlots)
        return;
    ++g.shared->present_serial;
    MemoryBarrier();
    auto& out = g.shared->slots[slot_index];
    out.frame_index = -1;
    out.ready = 0;
    MemoryBarrier();
    ++g.shared->present_serial;
}

void PublishStats(dwab_stream::StreamState state)
{
    if (!g.shared)
        return;
    int resident = 0;
    int ram_cached = 0;
    int ram_cached_lead = 0;
    uint64_t ram_cache_bytes = 0;
    {
        std::scoped_lock lock(g.mutex);
        for (int frame : g.slot_to_frame)
        {
            if (frame >= 0)
                ++resident;
        }
        ram_cached = RamCachedCountLocked();
        ram_cached_lead = RamCachedLeadLocked();
        ram_cache_bytes = g.ram_cache_bytes;
    }
    g.shared->state = static_cast<uint32_t>(state);
    g.shared->uploads = g.ring.UploadCount();
    g.shared->prepares = static_cast<uint64_t>(g.prepares.load());
    g.shared->current_frame = g.current.load();
    g.shared->resident_count = resident;
    g.shared->ram_cached_count = ram_cached;
    g.shared->ram_cached_lead = ram_cached_lead;
    g.shared->active_window = static_cast<int32_t>(ActiveWindowSize());
    g.shared->last_prepare_ms = g.last_prepare_ms.load();
    g.shared->last_upload_ms = g.ring.LastUploadMs();
    g.shared->ram_cache_bytes = ram_cache_bytes;
    MemoryBarrier();
}

int ResidentCountLocked()
{
    int resident = 0;
    for (int frame : g.slot_to_frame)
    {
        if (frame >= 0)
            ++resident;
    }
    return resident;
}

void TraceUploadRow(
    int frame_index,
    int ring_slot,
    const CudaDwabPreparedFrame& frame,
    double queue_wait_ms,
    double reconstruct_ms,
    double cuda_copy_ms,
    double bc6_ms,
    double upload_total_ms,
    double publish_ms,
    double prepare_to_resident_ms,
    int resident_count)
{
    if (!g.trace_log.is_open())
        return;

    std::scoped_lock trace_lock(g.trace_mutex);
    g.trace_log
        << "upload,"
        << frame_index << ','
        << ring_slot << ','
        << frame.prepare_ms << ','
        << frame.read_ms << ','
        << frame.cpu_decode_ms << ','
        << frame.ac_huffman_ms << ','
        << frame.dc_decode_ms << ','
        << frame.ac_meta_ms << ','
        << queue_wait_ms << ','
        << reconstruct_ms << ','
        << cuda_copy_ms << ','
        << bc6_ms << ','
        << upload_total_ms << ','
        << publish_ms << ','
        << prepare_to_resident_ms << ','
        << g.uploads.load() << ','
        << g.prepares.load() << ','
        << resident_count << ','
        << ActiveWindowSize() << ','
        << RequestedFrame() << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0
        << '\n';
}

void TraceRamUploadRow(
    int frame_index,
    int ring_slot,
    size_t payload_bytes,
    double queue_wait_ms,
    double upload_total_ms,
    double publish_ms,
    double prepare_to_resident_ms,
    int resident_count)
{
    if (!g.trace_log.is_open())
        return;

    std::scoped_lock trace_lock(g.trace_mutex);
    g.trace_log
        << "upload_ram,"
        << frame_index << ','
        << ring_slot << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << static_cast<double>(payload_bytes) << ','
        << queue_wait_ms << ','
        << 0.0 << ','
        << 0.0 << ','
        << 0.0 << ','
        << upload_total_ms << ','
        << publish_ms << ','
        << prepare_to_resident_ms << ','
        << g.uploads.load() << ','
        << g.prepares.load() << ','
        << resident_count << ','
        << ActiveWindowSize() << ','
        << RequestedFrame() << ','
        << static_cast<double>(payload_bytes) << ','
        << g.ring.LastDdsSlotCreateMs() << ','
        << g.ring.LastDdsSetupMs() << ','
        << g.ring.LastDStorageOpenMs() << ','
        << g.ring.LastDStorageSubmitMs() << ','
        << g.ring.LastDStorageWaitMs() << ','
        << g.ring.LastDdsRepackEncodeMs() << ','
        << g.ring.LastDdsExecuteWaitMs() << ','
        << (g.ring.LastDdsDirectTextureUpload() ? 1 : 0)
        << '\n';
}

int FindPrepareJobLocked()
{
    const int total = static_cast<int>(g.states.size());
    const int start = RequestedFrame();
    const int window = PrepareWindowSize();
    const int ram_window = RamCacheWindowSize();
    const bool producer_paused = ProducerPausedLocked();
    const int prefill_window = PrefillWindowSize();
    const bool prefill = g.uploads.load() < prefill_window;
    const int max_playback_lead = prefill
        ? std::min(window, prefill_window)
        : std::min(window, ActiveWindowSize() + kPlaybackPrepareLead);
    if (!producer_paused && PreparedLeadLocked() < max_playback_lead)
    {
        for (int offset = 0; offset < window; ++offset)
        {
            const int frame = WrapFrame(start + offset);
            if (g.states[static_cast<size_t>(frame)] == Missing)
            {
                g.states[static_cast<size_t>(frame)] = Preparing;
                return frame;
            }
        }
    }

    const int ram_start = std::min<int>(ActiveWindowSize(), ram_window);
    if (g.final_bc6_cache_enabled &&
        g.uploads.load() >= PrefillWindowSize() &&
        ram_window > ram_start &&
        (g.ram_cache_budget_bytes == 0 ||
         g.ram_cache_bytes < g.ram_cache_budget_bytes))
    {
        for (int offset = ram_start; offset < ram_window; ++offset)
        {
            const int frame = WrapFrame(start + offset);
            if (g.states[static_cast<size_t>(frame)] == Missing)
            {
                g.states[static_cast<size_t>(frame)] = Preparing;
                return frame;
            }
        }
    }

    return -1;
}

void PrepareWorker()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (!g.stop.load())
    {
        int slot_id = -1;
        int frame_index = -1;
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        {
            std::unique_lock lock(g.mutex);
            g.free_cv.wait(lock, [] { return g.stop.load() || !g.free_slots.empty(); });
            if (g.stop.load())
                return;
            slot_id = g.free_slots.back();
            g.free_slots.pop_back();
            frame = g.slots[static_cast<size_t>(slot_id)];
            frame_index = FindPrepareJobLocked();
            if (frame_index < 0)
            {
                const bool producer_paused = ProducerPausedLocked();
                g.free_slots.push_back(slot_id);
                lock.unlock();
                std::this_thread::sleep_for(producer_paused ? std::chrono::milliseconds(25) : std::chrono::milliseconds(1));
                continue;
            }
        }

        if (g.probe.is_dds_bc6u)
        {
            if (g.direct_storage_dds_enabled)
            {
                {
                    std::scoped_lock lock(g.mutex);
                    if (g.states[static_cast<size_t>(frame_index)] == Preparing)
                    {
                        g.states[static_cast<size_t>(frame_index)] = Prepared;
                        g.prepared_ready_time[static_cast<size_t>(frame_index)] = Clock::now();
                    }
                    g.free_slots.push_back(slot_id);
                }
                g.cv.notify_all();
                g.free_cv.notify_one();
                continue;
            }

            auto dds_payload = LoadDdsBc6Payload(frame_index);
            bool accepted = false;
            {
                std::scoped_lock lock(g.mutex);
                if (g.states[static_cast<size_t>(frame_index)] == Preparing)
                {
                    if (dds_payload)
                    {
                        accepted = StoreFinalBc6PayloadLocked(frame_index, dds_payload, true);
                        g.prepared_ready_time[static_cast<size_t>(frame_index)] = Clock::now();
                    }
                    if (!accepted)
                    {
                        g.states[static_cast<size_t>(frame_index)] = Missing;
                        std::wcerr << L"DDS BC6U load failed " << frame_index << L"\n";
                    }
                }
                g.free_slots.push_back(slot_id);
            }
            g.cv.notify_all();
            g.free_cv.notify_one();
            (void)accepted;
            continue;
        }

        if (auto disk_payload = LoadDiskBc6Payload(frame_index))
        {
            bool accepted = false;
            {
                std::scoped_lock lock(g.mutex);
                if (g.states[static_cast<size_t>(frame_index)] == Preparing)
                {
                    accepted = StoreFinalBc6PayloadLocked(frame_index, disk_payload, true);
                    g.prepared_ready_time[static_cast<size_t>(frame_index)] = Clock::now();
                    if (!accepted)
                        g.states[static_cast<size_t>(frame_index)] = Missing;
                }
                g.free_slots.push_back(slot_id);
            }
            g.cv.notify_all();
            g.free_cv.notify_one();
            (void)accepted;
            continue;
        }

        std::wstring error;
        const bool ok = PrepareDwabFrameCudaInput(g.probe.files[static_cast<size_t>(frame_index)], g.chunk_threads, *frame, error);
        {
            std::scoped_lock lock(g.mutex);
            if (ok)
            {
                g.last_prepare_ms = frame->prepare_ms;
                g.prepared[static_cast<size_t>(frame_index)] = frame;
                g.prepared_slot[static_cast<size_t>(frame_index)] = slot_id;
                g.prepared_ram_bytes[static_cast<size_t>(frame_index)] = 0;
                g.states[static_cast<size_t>(frame_index)] = Prepared;
                g.prepared_ready_time[static_cast<size_t>(frame_index)] = Clock::now();
                ++g.prepares;
            }
            else
            {
                g.free_slots.push_back(slot_id);
                g.states[static_cast<size_t>(frame_index)] = Missing;
                std::wcerr << L"prepare failed " << frame_index << L": " << error << L"\n";
            }
        }
        g.cv.notify_all();
        g.free_cv.notify_one();
    }
}

int FindEncodeJobLocked()
{
    if (!g.final_bc6_cache_enabled)
        return -1;
    if (g.uploads.load() < PrefillWindowSize())
        return -1;

    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return -1;

    const int start = RequestedFrame();
    const int begin = std::min<int>(ActiveWindowSize(), total);
    const int end = RamCacheWindowSize();
    if (end <= begin)
        return -1;

    for (int offset = begin; offset < end; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        const size_t index = static_cast<size_t>(frame);
        if (g.states[index] == Prepared)
        {
            g.states[index] = Encoding;
            return frame;
        }
    }
    return -1;
}

void RamEncodeWorker()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (!g.stop.load())
    {
        int frame_index = -1;
        int prep_slot = -1;
        Clock::time_point prepared_at {};
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        {
            std::unique_lock lock(g.mutex);
            g.cv.wait_for(lock, std::chrono::milliseconds(10), [] {
                return g.stop.load() || std::any_of(g.states.begin(), g.states.end(), [](uint8_t s) { return s == Prepared; });
            });
            if (g.stop.load())
                return;

            frame_index = FindEncodeJobLocked();
            if (frame_index < 0)
                continue;

            const size_t index = static_cast<size_t>(frame_index);
            frame = g.prepared[index];
            prep_slot = g.prepared_slot[index];
            prepared_at = g.prepared_ready_time[index];
            g.prepared[index].reset();
            g.prepared_slot[index] = -1;
        }

        std::vector<uint8_t> bc6_payload;
        std::wstring error;
        const bool ok = frame && g.ram_encoder.EncodePreparedCudaToBc6Payload(*frame, bc6_payload, error);
        std::shared_ptr<std::vector<uint8_t>> bc6_payload_shared;
        if (ok && !bc6_payload.empty())
            bc6_payload_shared = std::make_shared<std::vector<uint8_t>>(std::move(bc6_payload));
        {
            std::scoped_lock lock(g.mutex);
            const size_t index = static_cast<size_t>(frame_index);
            if (bc6_payload_shared)
            {
                if (StoreFinalBc6PayloadLocked(frame_index, bc6_payload_shared, true))
                {
                    g.prepared_ready_time[index] = prepared_at;
                }
                else
                {
                    g.final_bc6_payloads[index].reset();
                    g.final_bc6_bytes[index] = 0;
                    g.states[index] = Missing;
                }
            }
            else
            {
                g.final_bc6_payloads[index].reset();
                g.final_bc6_bytes[index] = 0;
                g.states[index] = Missing;
                std::wcerr << L"ram encode failed " << frame_index << L": " << error << L"\n";
            }
            if (prep_slot >= 0)
                g.free_slots.push_back(prep_slot);
        }
        if (bc6_payload_shared)
            SaveDiskBc6Payload(frame_index, *bc6_payload_shared);
        g.cv.notify_all();
        g.free_cv.notify_one();
    }
}

int FindUploadJobLocked(uint8_t& source_state)
{
    if (ProducerPausedLocked())
        return -1;

    const int total = static_cast<int>(g.states.size());
    const int start = RequestedFrame();
    const int prefill_window = PrefillWindowSize();
    const int window = g.uploads.load() < prefill_window ? prefill_window : ActiveWindowSize();
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        const uint8_t state = g.states[static_cast<size_t>(frame)];
        if (state == Prepared || state == RamCached)
        {
            source_state = state;
            g.states[static_cast<size_t>(frame)] = Uploading;
            return frame;
        }
    }
    return -1;
}

void UploadWorker()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    while (!g.stop.load())
    {
        int frame_index = -1;
        int prep_slot = -1;
        int ring_slot_id = -1;
        uint8_t source_state = Prepared;
        Clock::time_point prepared_at {};
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        std::shared_ptr<std::vector<uint8_t>> cached_bc6_payload;
        {
            std::unique_lock lock(g.mutex);
            g.cv.wait_for(lock, std::chrono::milliseconds(10), [] {
                return g.stop.load() || std::any_of(g.states.begin(), g.states.end(), [](uint8_t s) { return s == Prepared || s == RamCached; });
            });
            if (g.stop.load())
                return;
            frame_index = FindUploadJobLocked(source_state);
            if (frame_index < 0)
            {
                const bool producer_paused = ProducerPausedLocked();
                lock.unlock();
                if (producer_paused)
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
                continue;
            }
            if (!TryConsumeUploadPermitLocked())
            {
                g.states[static_cast<size_t>(frame_index)] = source_state;
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            ring_slot_id = AcquireUploadSlotLocked(frame_index);
            if (ring_slot_id < 0)
            {
                g.states[static_cast<size_t>(frame_index)] = source_state;
                continue;
            }
            PublishSlotReservedStable(static_cast<size_t>(ring_slot_id));
            if (source_state == RamCached)
            {
                cached_bc6_payload = g.final_bc6_payloads[static_cast<size_t>(frame_index)];
            }
            else
            {
                frame = g.prepared[static_cast<size_t>(frame_index)];
                prep_slot = g.prepared_slot[static_cast<size_t>(frame_index)];
            }
            prepared_at = g.prepared_ready_time[static_cast<size_t>(frame_index)];
            if (source_state != RamCached && g.prepared_ram_bytes[static_cast<size_t>(frame_index)] > 0)
            {
                g.ram_cache_bytes -= std::min(g.ram_cache_bytes, g.prepared_ram_bytes[static_cast<size_t>(frame_index)]);
                g.prepared_ram_bytes[static_cast<size_t>(frame_index)] = 0;
            }
            if (source_state != RamCached)
            {
                g.prepared[static_cast<size_t>(frame_index)].reset();
                g.prepared_slot[static_cast<size_t>(frame_index)] = -1;
            }
        }

        const size_t ring_slot = static_cast<size_t>(ring_slot_id);
        std::wstring error;
        const auto upload_started = Clock::now();
        const double queue_wait_ms = prepared_at.time_since_epoch().count() != 0 ? MsBetween(prepared_at, upload_started) : 0.0;
        std::vector<uint8_t> new_bc6_payload;
        const bool direct_storage_dds =
            g.direct_storage_dds_enabled &&
            g.probe.is_dds_bc6u &&
            source_state == Prepared;
        if (direct_storage_dds)
        {
            struct BatchJob
            {
                int frame = -1;
                int slot = -1;
                Clock::time_point prepared_at {};
            };

            std::vector<BatchJob> batch;
            batch.push_back(BatchJob { frame_index, ring_slot_id, prepared_at });
            {
                std::unique_lock lock(g.mutex);
                while (static_cast<int>(batch.size()) < kDirectStorageDdsUploadBatch)
                {
                    uint8_t extra_state = Prepared;
                    const int extra_frame = FindUploadJobLocked(extra_state);
                    if (extra_frame < 0)
                        break;
                    if (extra_state != Prepared)
                    {
                        g.states[static_cast<size_t>(extra_frame)] = extra_state;
                        break;
                    }
                    if (!TryConsumeUploadPermitLocked())
                    {
                        g.states[static_cast<size_t>(extra_frame)] = extra_state;
                        break;
                    }
                    const int extra_slot = AcquireUploadSlotLocked(extra_frame);
                    if (extra_slot < 0)
                    {
                        g.states[static_cast<size_t>(extra_frame)] = extra_state;
                        break;
                    }
                    PublishSlotReservedStable(static_cast<size_t>(extra_slot));
                    batch.push_back(BatchJob {
                        extra_frame,
                        extra_slot,
                        g.prepared_ready_time[static_cast<size_t>(extra_frame)]
                    });
                }
            }

            std::vector<D3D12SharedTextureRing::DdsFileUpload> uploads;
            uploads.reserve(batch.size());
            for (const BatchJob& job : batch)
            {
                uploads.push_back(D3D12SharedTextureRing::DdsFileUpload {
                    static_cast<size_t>(job.slot),
                    job.frame,
                    g.probe.files[static_cast<size_t>(job.frame)]
                });
            }

            const bool ok = g.ring.UploadBc6DdsFilesToSlots(
                uploads,
                g.probe.first_frame.payload_offset,
                g.probe.first_frame.payload_bytes,
                error);
            const double upload_total_ms = g.ring.LastUploadMs();
            const auto upload_finished = Clock::now();
            for (const BatchJob& job : batch)
            {
                double publish_ms = 0.0;
                double prepare_to_resident_ms = 0.0;
                int resident_after = 0;
                {
                    std::scoped_lock lock(g.mutex);
                    const size_t ring_slot = static_cast<size_t>(job.slot);
                    if (ok)
                    {
                        if (ring_slot < g.slot_to_frame.size())
                        {
                            const int old_frame = g.slot_to_frame[ring_slot];
                            if (old_frame >= 0 && old_frame < static_cast<int>(g.frame_to_slot.size()))
                            {
                                g.frame_to_slot[static_cast<size_t>(old_frame)] = -1;
                                if (g.states[static_cast<size_t>(old_frame)] == Resident)
                                    g.states[static_cast<size_t>(old_frame)] = Missing;
                            }
                            g.slot_to_frame[ring_slot] = job.frame;
                        }
                        if (job.frame >= 0 && job.frame < static_cast<int>(g.frame_to_slot.size()))
                            g.frame_to_slot[static_cast<size_t>(job.frame)] = job.slot;
                        g.states[static_cast<size_t>(job.frame)] = Resident;
                        ++g.uploads;
                        g.current = job.frame;
                        const auto publish_started = Clock::now();
                        PublishSlotStable(ring_slot);
                        publish_ms = MsBetween(publish_started, Clock::now());
                        prepare_to_resident_ms = job.prepared_at.time_since_epoch().count() != 0
                            ? MsBetween(job.prepared_at, upload_finished)
                            : upload_total_ms;
                        resident_after = ResidentCountLocked();
                    }
                    else
                    {
                        if (ring_slot < g.slot_to_frame.size())
                            g.slot_to_frame[ring_slot] = -1;
                        g.states[static_cast<size_t>(job.frame)] = Missing;
                    }
                }
                if (ok)
                {
                    const double job_queue_wait_ms = job.prepared_at.time_since_epoch().count() != 0
                        ? MsBetween(job.prepared_at, upload_started)
                        : 0.0;
                    TraceRamUploadRow(
                        job.frame,
                        job.slot,
                        static_cast<size_t>(g.probe.first_frame.payload_bytes),
                        job_queue_wait_ms,
                        upload_total_ms,
                        publish_ms,
                        prepare_to_resident_ms,
                        resident_after);
                }
            }
            if (!ok)
                std::wcerr << L"d3d12 batch upload failed: " << error << L"\n";
            g.free_cv.notify_one();
            continue;
        }
        const bool ok = direct_storage_dds
            ? g.ring.UploadBc6DdsFileToSlot(
                ring_slot,
                frame_index,
                g.probe.files[static_cast<size_t>(frame_index)],
                g.probe.first_frame.payload_offset,
                g.probe.first_frame.payload_bytes,
                error)
            : (source_state == RamCached
                ? (cached_bc6_payload && g.ring.UploadBc6PayloadToSlot(ring_slot, frame_index, *cached_bc6_payload, error))
                : (frame && g.ring.UploadPreparedCudaToSlot(
                    ring_slot,
                    frame_index,
                    *frame,
                    g.final_bc6_cache_enabled ? &new_bc6_payload : nullptr,
                    error)));
        const double reconstruct_ms = g.ring.LastReconstructMs();
        const double cuda_copy_ms = g.ring.LastCudaCopyMs();
        const double bc6_ms = g.ring.LastBc6DispatchMs();
        const double upload_total_ms = g.ring.LastUploadMs();
        double publish_ms = 0.0;
        double prepare_to_resident_ms = 0.0;
        int resident_after = 0;
        std::shared_ptr<std::vector<uint8_t>> new_bc6_payload_shared;
        if (ok && !new_bc6_payload.empty())
            new_bc6_payload_shared = std::make_shared<std::vector<uint8_t>>(std::move(new_bc6_payload));
        {
            std::scoped_lock lock(g.mutex);
            if (ok)
            {
                if (ring_slot < g.slot_to_frame.size())
                {
                    const int old_frame = g.slot_to_frame[ring_slot];
                    if (old_frame >= 0 && old_frame < static_cast<int>(g.frame_to_slot.size()))
                    {
                        g.frame_to_slot[static_cast<size_t>(old_frame)] = -1;
                        if (g.states[static_cast<size_t>(old_frame)] == Resident)
                            g.states[static_cast<size_t>(old_frame)] =
                                HasFinalBc6PayloadLocked(old_frame) ? RamCached : Missing;
                    }
                    g.slot_to_frame[ring_slot] = frame_index;
                }
                if (frame_index >= 0 && frame_index < static_cast<int>(g.frame_to_slot.size()))
                    g.frame_to_slot[static_cast<size_t>(frame_index)] = static_cast<int>(ring_slot);
                if (new_bc6_payload_shared && frame_index >= 0 && frame_index < static_cast<int>(g.final_bc6_payloads.size()))
                {
                    StoreFinalBc6PayloadLocked(frame_index, new_bc6_payload_shared, false);
                }
                g.states[static_cast<size_t>(frame_index)] = Resident;
                ++g.uploads;
                g.current = frame_index;
                const auto publish_started = Clock::now();
                PublishSlotStable(ring_slot);
                publish_ms = MsBetween(publish_started, Clock::now());
                prepare_to_resident_ms = prepared_at.time_since_epoch().count() != 0 ? MsBetween(prepared_at, Clock::now()) : upload_total_ms;
                resident_after = ResidentCountLocked();
            }
            else
            {
                if (ring_slot < g.slot_to_frame.size())
                    g.slot_to_frame[ring_slot] = -1;
                g.states[static_cast<size_t>(frame_index)] =
                    source_state == RamCached && HasFinalBc6PayloadLocked(frame_index) ? RamCached : Missing;
                std::wcerr << L"d3d12 upload failed " << frame_index << L": " << error << L"\n";
            }
            if (prep_slot >= 0)
                g.free_slots.push_back(prep_slot);
        }
        g.free_cv.notify_one();
        if (new_bc6_payload_shared)
            SaveDiskBc6Payload(frame_index, *new_bc6_payload_shared);
        if (ok && frame)
        {
            TraceUploadRow(
                frame_index,
                ring_slot_id,
                *frame,
                queue_wait_ms,
                reconstruct_ms,
                cuda_copy_ms,
                bc6_ms,
                upload_total_ms,
                publish_ms,
                prepare_to_resident_ms,
                resident_after);
        }
        else if (ok && cached_bc6_payload)
        {
            TraceRamUploadRow(
                frame_index,
                ring_slot_id,
                cached_bc6_payload->size(),
                queue_wait_ms,
                upload_total_ms,
                publish_ms,
                prepare_to_resident_ms,
                resident_after);
        }
        else if (ok && direct_storage_dds)
        {
            TraceRamUploadRow(
                frame_index,
                ring_slot_id,
                static_cast<size_t>(g.probe.first_frame.payload_bytes),
                queue_wait_ms,
                upload_total_ms,
                publish_ms,
                prepare_to_resident_ms,
                resident_after);
        }
    }
}
}

int wmain(int argc, wchar_t** argv)
{
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    const std::filesystem::path folder = argc > 1 ? argv[1] : L"E:\\ExrPlayer\\TestFootage\\Front";
    bool serve = false;
    int max_frames = 240;
    for (int i = 2; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--serve")
        {
            serve = true;
            max_frames = INT_MAX;
        }
        else if (arg == L"--parent-pid" && (i + 1) < argc)
        {
            g.parent_pid = static_cast<DWORD>(_wtoi(argv[++i]));
        }
        else if (arg == L"--stream-name" && (i + 1) < argc)
        {
            g.stream_name_override = argv[++i];
        }
        else if (arg == L"--bc6u")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            g.bc6_quality = 1;
        }
        else if (arg == L"--bc6u-fast")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            g.bc6_quality = 0;
        }
        else if (arg == L"--bc6u-normal" || arg == L"--bc6u-high")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            g.bc6_quality = 1;
        }
        else if ((arg == L"--bc6u-quality" || arg == L"--bc6-quality") && (i + 1) < argc)
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            g.bc6_quality = ParseBc6Quality(argv[++i]);
        }
        else if (arg == L"--rgba16f")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Rgba16Float;
        }
        else if ((arg == L"--format" || arg == L"--texture-format") && (i + 1) < argc)
        {
            std::wstring value = argv[++i];
            std::transform(value.begin(), value.end(), value.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            if (value == L"bc6u" || value == L"bc6h" || value == L"bc6h_uf16")
                g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
            else if (value == L"rgba16f" || value == L"float16" || value == L"half")
                g.output_format = D3D12SharedTextureRing::OutputFormat::Rgba16Float;
            else
                std::wcerr << L"warning: unknown texture format '" << value << L"', keeping " << OutputFormatName() << L"\n";
        }
        else if (arg == L"--prepare-workers" && (i + 1) < argc)
        {
            g.prepare_workers = std::clamp(_wtoi(argv[++i]), 1, 96);
        }
        else if (arg == L"--prepare-slots" && (i + 1) < argc)
        {
            g.prepare_slots = std::clamp(_wtoi(argv[++i]), 8, 512);
        }
        else if (arg == L"--prepare-ahead" && (i + 1) < argc)
        {
            g.prepare_ahead_frames = std::clamp(_wtoi(argv[++i]), 0, 4096);
        }
        else if (arg == L"--active-window" && (i + 1) < argc)
        {
            g.active_window_slots = std::clamp(_wtoi(argv[++i]), 0, kRingSlots - 4);
        }
        else if (arg == L"--chunk-threads" && (i + 1) < argc)
        {
            g.chunk_threads = std::clamp(_wtoi(argv[++i]), 1, 128);
        }
        else if ((arg == L"--start-frame" || arg == L"--benchmark-start") && (i + 1) < argc)
        {
            g.benchmark_start_frame = std::max(0, _wtoi(argv[++i]));
        }
        else if ((arg == L"--vram-budget-percent" || arg == L"--resident-budget-percent") && (i + 1) < argc)
        {
            g.resident_budget_percent = static_cast<uint64_t>(std::clamp(_wtoi(argv[++i]), 1, 100));
        }
        else if ((arg == L"--ram-cache-window" || arg == L"--system-ram-cache-window") && (i + 1) < argc)
        {
            g.ram_cache_window_frames = std::clamp(_wtoi(argv[++i]), 0, 32768);
        }
        else if ((arg == L"--ram-cache-budget-percent" || arg == L"--system-ram-budget-percent") && (i + 1) < argc)
        {
            g.ram_cache_budget_percent = static_cast<uint64_t>(std::clamp(_wtoi(argv[++i]), 1, 100));
        }
        else if (arg == L"--no-hybrid-cache")
        {
            g.hybrid_cache_enabled = false;
        }
        else if (arg == L"--hybrid-cache")
        {
            g.hybrid_cache_enabled = true;
        }
        else if (arg == L"--disk-bc6-cache")
        {
            g.disk_bc6_cache_enabled = true;
            if ((i + 1) < argc && argv[i + 1][0] != L'-')
                g.disk_bc6_cache_dir = argv[++i];
        }
        else if ((arg == L"--disk-bc6-cache-dir" || arg == L"--bc6-cache-dir") && (i + 1) < argc)
        {
            g.disk_bc6_cache_enabled = true;
            g.disk_bc6_cache_dir = argv[++i];
        }
        else if (arg == L"--no-disk-bc6-cache")
        {
            g.disk_bc6_cache_enabled = false;
            g.disk_bc6_cache_dir.clear();
        }
        else if (arg == L"--direct-storage-dds" || arg == L"--dstorage-dds")
        {
            g.direct_storage_dds_enabled = true;
        }
        else if (arg == L"--no-direct-storage-dds" || arg == L"--no-dstorage-dds")
        {
            g.direct_storage_dds_enabled = false;
        }
        else if (arg == L"--trace-log" && (i + 1) < argc)
        {
            g.trace_log_path = argv[++i];
        }
        else if (!serve)
        {
            max_frames = std::max(1, _wtoi(argv[i]));
        }
    }

    g.prepare_slots = std::max(g.prepare_slots, g.prepare_workers * 4);

    std::wcerr << L"dwab d3d12 streamer starting folder=" << folder.wstring()
               << L" serve=" << (serve ? L"true" : L"false")
               << L" format=" << OutputFormatName()
               << L" bc6mode=" << Bc6QualityName()
               << L" prepareWorkers=" << g.prepare_workers
               << L" chunkThreads=" << g.chunk_threads
               << L" prepareSlots=" << g.prepare_slots
               << L" prepareAhead=" << g.prepare_ahead_frames
               << L" startFrame=" << g.benchmark_start_frame
               << L" activeWindow=" << g.active_window_slots
               << L" vramBudgetPercent=" << g.resident_budget_percent
               << L" hybridCache=" << (g.hybrid_cache_enabled ? L"true" : L"false")
               << L" diskBc6Cache=" << (g.disk_bc6_cache_enabled ? L"true" : L"false")
               << L" ramCacheWindow=" << g.ram_cache_window_frames
               << L" ramCacheBudgetPercent=" << g.ram_cache_budget_percent
               << L" directStorageDds=" << (g.direct_storage_dds_enabled ? L"true" : L"false")
               << L" parentPid=" << g.parent_pid << L"\n";

    if (g.parent_pid != 0)
    {
        g.parent_process = OpenProcess(SYNCHRONIZE, FALSE, g.parent_pid);
        if (!g.parent_process)
        {
            std::wcerr << L"warning: unable to open parent process " << g.parent_pid << L"; sidecar will rely on receiver shutdown\n";
        }
    }

    std::wstring error;
    std::wcerr << L"probing sequence...\n";
    if (!ProbeSequenceFolder(folder, g.probe, error))
    {
        std::wcerr << L"probe failed: " << error << L"\n";
        return 2;
    }
    std::wcerr << L"probe ok frames=" << g.probe.files.size()
               << L" size=" << g.probe.first_frame.width << L"x" << g.probe.first_frame.height
               << L" source=" << (g.probe.is_dds_bc6u ? L"DDS_BC6U" : L"EXR")
               << L"\n";
    if (g.probe.is_dds_bc6u && g.output_format != D3D12SharedTextureRing::OutputFormat::Bc6u)
    {
        std::wcerr << L"DDS BC6U input requires BC6U output format.\n";
        return 2;
    }
    if (g.disk_bc6_cache_enabled)
    {
        if (g.output_format != D3D12SharedTextureRing::OutputFormat::Bc6u)
        {
            std::wcerr << L"warning: disk BC6 cache requires BC6U output; disabling disk cache\n";
            g.disk_bc6_cache_enabled = false;
        }
        else
        {
            if (g.disk_bc6_cache_dir.empty())
            {
                g.disk_bc6_cache_dir =
                    folder /
                    L".dwab_bc6_cache" /
                    (std::to_wstring(g.probe.first_frame.width) + L"x" +
                     std::to_wstring(g.probe.first_frame.height) + L"_q" +
                     std::to_wstring(std::max(0, g.bc6_quality)));
            }
            std::error_code ec;
            std::filesystem::create_directories(g.disk_bc6_cache_dir, ec);
            if (ec)
            {
                std::wcerr << L"warning: could not create disk BC6 cache dir "
                           << g.disk_bc6_cache_dir.wstring() << L"; disabling disk cache\n";
                g.disk_bc6_cache_enabled = false;
            }
            else
            {
                std::wcerr << L"disk BC6 cache dir=" << g.disk_bc6_cache_dir.wstring() << L"\n";
            }
        }
    }

    const std::wstring stream_name = MakeStreamName(folder);
    const dwab_stream::TextureFormat protocol_format = ProtocolTextureFormat();
    const auto desired_sizing = dwab_stream_sizing::MakePlaybackSizing(
        static_cast<int>(g.probe.files.size()),
        g.probe.first_frame.width,
        g.probe.first_frame.height,
        protocol_format,
        dwab_stream_sizing::kDefaultPlaybackFps,
        kRingSlots - dwab_stream_sizing::kRingGuardSlots);
    const bool direct_storage_dds_sequence = g.direct_storage_dds_enabled && g.probe.is_dds_bc6u;
    if (direct_storage_dds_sequence)
    {
        g.hybrid_cache_enabled = false;
        g.final_bc6_cache_enabled = false;
        g.disk_bc6_cache_enabled = false;
        g.ram_cache_window_frames = 0;
    }
    const bool auto_active_window = g.active_window_slots <= 0;
    const bool auto_prepare_ahead = g.prepare_ahead_frames <= 0;
    int requested_active_window = auto_active_window
        ? desired_sizing.active_window_frames
        : g.active_window_slots;
    if (direct_storage_dds_sequence)
    {
        requested_active_window = (auto_active_window ||
            requested_active_window > dwab_stream_sizing::kDirectStorageDdsActiveWindowFrames)
            ? dwab_stream_sizing::kDirectStorageDdsActiveWindowFrames
            : requested_active_window;
    }
    const size_t budgeted_ring_slots = BudgetedRingSlotCount(
        g.probe.first_frame.width,
        g.probe.first_frame.height,
        g.probe.files.size(),
        g.output_format);
    const size_t requested_ring_slots = std::min<size_t>(
        std::max<size_t>(1, g.probe.files.size()),
        static_cast<size_t>(std::max<int>(1, requested_active_window)) + dwab_stream_sizing::kRingGuardSlots);
    const size_t ring_slots = std::min(budgeted_ring_slots, requested_ring_slots);
    g.active_window_slots = std::min<int>(
        requested_active_window,
        std::max<int>(1, static_cast<int>(ring_slots) - dwab_stream_sizing::kRingGuardSlots));
    const int prepare_lead = direct_storage_dds_sequence
        ? dwab_stream_sizing::kDirectStorageDdsPrepareLeadFrames
        : dwab_stream_sizing::kPrepareLeadFrames;
    const int max_prepare_ahead = g.active_window_slots + prepare_lead;
    g.prepare_ahead_frames = auto_prepare_ahead
        ? std::min<int>(
            static_cast<int>(std::max<size_t>(1, g.probe.files.size())),
            max_prepare_ahead)
        : std::min<int>(
            static_cast<int>(std::max<size_t>(1, g.probe.files.size())),
            std::max<int>(g.active_window_slots, std::min<int>(g.prepare_ahead_frames, max_prepare_ahead)));
    if (g.hybrid_cache_enabled)
    {
        g.ram_cache_budget_bytes = QuerySystemRamCacheBudgetBytes();
        if (g.ram_cache_window_frames <= 0)
        {
            const int total_frames = static_cast<int>(std::max<size_t>(1, g.probe.files.size()));
            g.ram_cache_window_frames = total_frames;
        }
        g.ram_cache_window_frames = std::max<int>(g.ram_cache_window_frames, g.prepare_ahead_frames);
    }
    const uint64_t resident_bytes = dwab_stream_sizing::EstimateResidentTextureBytes(
        g.probe.first_frame.width,
        g.probe.first_frame.height,
        protocol_format);
    const uint64_t resident_budget = QueryAvailableResidentBudgetBytes();
    std::wcerr << L"initializing d3d12 ring metadata slots=" << ring_slots
               << L" budgetedSlots=" << budgeted_ring_slots
               << L" format=" << OutputFormatName()
               << L" bc6mode=" << Bc6QualityName()
               << L" estimatedFrameMiB=" << (resident_bytes / dwab_stream_sizing::kMiB)
               << L" residentBudgetMiB=" << (resident_budget / dwab_stream_sizing::kMiB)
               << L" residentBudgetPercent=" << g.resident_budget_percent
               << L" ramCacheWindow=" << (g.hybrid_cache_enabled ? g.ram_cache_window_frames : 0)
               << L" ramCacheBudgetMiB=" << (g.ram_cache_budget_bytes / dwab_stream_sizing::kMiB)
               << L" estimatedProcessMs=" << desired_sizing.estimated_process_ms
               << L" desiredWarmup=" << desired_sizing.warmup_frames
               << L" autoActive=" << (auto_active_window ? L"true" : L"false")
               << L" autoPrepareAhead=" << (auto_prepare_ahead ? L"true" : L"false")
               << L" prepareAhead=" << g.prepare_ahead_frames
               << L" activeWindow=" << g.active_window_slots << L"...\n";
    if (!g.ring.Initialize(g.probe.first_frame.width, g.probe.first_frame.height, ring_slots, stream_name, g.output_format, g.bc6_quality, error))
    {
        std::wcerr << L"d3d12 ring failed: " << error << L"\n";
        return 3;
    }
    if (g.probe.is_dds_bc6u && g.direct_storage_dds_enabled)
    {
        const auto prime_started = Clock::now();
        if (!g.ring.PrimeDirectStorage(error))
        {
            std::wcerr << L"DirectStorage prime failed: " << error << L"\n";
            return 3;
        }
        std::wcerr << L"DirectStorage DDS path primed in "
                   << MsBetween(prime_started, Clock::now()) << L" ms\n";
    }
    g.final_bc6_cache_enabled =
        g.hybrid_cache_enabled &&
        g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u &&
        !(g.probe.is_dds_bc6u && g.direct_storage_dds_enabled);
    if (g.final_bc6_cache_enabled)
    {
        const std::wstring encoder_name = stream_name + L"_RamEncoder";
        if (!g.ram_encoder.Initialize(g.probe.first_frame.width, g.probe.first_frame.height, 1, encoder_name, g.output_format, g.bc6_quality, error))
        {
            std::wcerr << L"d3d12 RAM encoder failed: " << error << L"\n";
            return 3;
        }
    }
    std::wcerr << L"d3d12 ring metadata ok\n";
    std::wcerr << L"publishing shared stream " << stream_name << L"...\n";
    if (!InitShared(stream_name, folder, error))
    {
        std::wcerr << L"shared state failed: " << error << L"\n";
        return 4;
    }
    if (g.shared && g.benchmark_start_frame > 0)
    {
        g.shared->requested_frame = WrapFrame(g.benchmark_start_frame);
        g.shared->current_frame = g.shared->requested_frame;
        g.current = g.shared->requested_frame;
    }
    std::wcerr << L"shared stream published\n";

    g.states.assign(g.probe.files.size(), Missing);
    g.frame_to_slot.assign(g.probe.files.size(), -1);
    g.slot_to_frame.assign(g.ring.SlotCount(), -1);
    g.prepared.resize(g.probe.files.size());
    g.prepared_slot.assign(g.probe.files.size(), -1);
    g.prepared_ram_bytes.assign(g.probe.files.size(), 0);
    g.final_bc6_payloads.resize(g.probe.files.size());
    g.final_bc6_bytes.assign(g.probe.files.size(), 0);
    g.prepared_ready_time.resize(g.probe.files.size());
    for (int i = 0; i < g.prepare_slots; ++i)
    {
        g.slots.push_back(std::make_shared<CudaDwabPreparedFrame>());
        g.free_slots.push_back(i);
    }

    std::wcout << L"dwab d3d12 stream shared memory: " << stream_name << L"\n";
    std::wcout << L"shared textures: " << ring_slots << L" size=" << g.probe.first_frame.width << L"x" << g.probe.first_frame.height << L"\n";

    if (!g.trace_log_path.empty())
    {
        g.trace_log.open(g.trace_log_path, std::ios::binary);
        if (g.trace_log)
        {
            g.trace_log << "event,frame,slot,prepareTotalMs,fileReadMs,cpuDwabDecodeMs,acHuffmanMs,dcDecodeMs,acMetaScanMs,queueWaitMs,cudaReconstructMs,cudaToD3DCopyMs,bc6CompressUploadMs,uploadTotalMs,publishMs,prepareToResidentMs,uploads,prepares,resident,activeWindow,requestedFrame,payloadBytes,ddsSlotCreateMs,ddsSetupMs,dstorageOpenMs,dstorageSubmitMs,dstorageWaitMs,ddsRepackEncodeMs,ddsExecuteWaitMs,ddsDirectTexture\n";
        }
        else
        {
            std::wcerr << L"warning: could not open trace log " << g.trace_log_path.wstring() << L"\n";
        }
    }

    std::vector<std::thread> workers;
    for (int i = 0; i < g.prepare_workers; ++i)
        workers.emplace_back(PrepareWorker);
    std::thread ram_encoder_worker;
    if (g.final_bc6_cache_enabled)
        ram_encoder_worker = std::thread(RamEncodeWorker);
    std::thread uploader(UploadWorker);

    const auto started = std::chrono::steady_clock::now();
    auto next_stats_publish = started;
    int last_report = -1;
    uint64_t last_request_serial = g.shared ? g.shared->request_serial : 0;
    while (!g.stop.load())
    {
        const auto loop_now = std::chrono::steady_clock::now();
        if (g.parent_process && WaitForSingleObject(g.parent_process, 0) == WAIT_OBJECT_0)
        {
            std::wcerr << L"parent process exited; shutting down sidecar\n";
            break;
        }

        const uint64_t request_serial = g.shared ? g.shared->request_serial : last_request_serial;
        if (request_serial != last_request_serial)
        {
            last_request_serial = request_serial;
            if (!direct_storage_dds_sequence)
                PublishAllSlotsStable();
            g.cv.notify_one();
        }

        const int uploaded = g.uploads.load();
        if (!direct_storage_dds_sequence)
        {
            std::scoped_lock lock(g.mutex);
            EvictRamCacheLocked();
        }
        const auto stats_interval = direct_storage_dds_sequence
            ? std::chrono::milliseconds(250)
            : std::chrono::milliseconds(16);
        if (loop_now >= next_stats_publish)
        {
            PublishStats(dwab_stream::StreamState::Caching);
            next_stats_publish = loop_now + stats_interval;
        }
        const int report_interval = (g.direct_storage_dds_enabled && g.probe.is_dds_bc6u) ? 240 : 30;
        if (!direct_storage_dds_sequence && uploaded != last_report && (uploaded % report_interval) == 0)
        {
            last_report = uploaded;
            int ram_cached = 0;
            uint64_t ram_mib = 0;
            {
                std::scoped_lock lock(g.mutex);
                ram_cached = RamCachedCountLocked();
                ram_mib = g.ram_cache_bytes / dwab_stream_sizing::kMiB;
            }
            std::wcout << L"uploaded=" << uploaded
                       << L" prepares=" << g.prepares.load()
                       << L" prepMs=" << g.last_prepare_ms.load()
                       << L" uploadMs=" << g.ring.LastUploadMs()
                       << L" reconstructMs=" << g.ring.LastReconstructMs()
                       << L" cudaCopyMs=" << g.ring.LastCudaCopyMs()
                      << L" bc6GpuWaitMs=" << g.ring.LastBc6DispatchMs()
                      << L" ramCached=" << ram_cached
                      << L" ramMiB=" << ram_mib
                      << L" diskHits=" << g.disk_cache_hits.load()
                      << L" diskWrites=" << g.disk_cache_writes.load()
                      << L"\n";
        }
        if (!serve && uploaded >= std::min<int>(max_frames, static_cast<int>(g.probe.files.size())))
            break;
        std::this_thread::sleep_for(serve ? std::chrono::milliseconds(16) : std::chrono::milliseconds(10));
        if (!serve && std::chrono::steady_clock::now() - started > std::chrono::minutes(5))
            break;
    }

    g.stop = true;
    g.cv.notify_all();
    g.free_cv.notify_all();
    for (auto& worker : workers)
        worker.join();
    if (ram_encoder_worker.joinable())
        ram_encoder_worker.join();
    uploader.join();
    PublishStats(dwab_stream::StreamState::Stopped);
    if (g.trace_log.is_open())
        g.trace_log.close();
    ShutdownShared();
    g.ram_encoder.Shutdown();
    g.ring.Shutdown();
    if (g.parent_process)
    {
        CloseHandle(g.parent_process);
        g.parent_process = nullptr;
    }
    timeEndPeriod(1);
    return 0;
}
