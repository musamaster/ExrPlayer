#include "cuda_dwab_decoder.h"
#include "d3d12_shared_ring.h"
#include "dwab_stream_protocol.h"
#include "sequence_probe.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cwctype>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
enum FrameState : uint8_t { Missing = 0, Preparing = 1, Prepared = 2, Uploading = 3, Resident = 4 };
constexpr int kReservedSlot = -2;
constexpr int kRingSlots = 512;
constexpr int kPrepareSlots = 96;
constexpr int kPrepareWorkers = 24;
constexpr int kPrepareAheadFrames = 1024;

struct State
{
    SequenceProbeResult probe;
    D3D12SharedTextureRing ring;
    std::vector<uint8_t> states;
    std::vector<int> frame_to_slot;
    std::vector<int> slot_to_frame;
    std::vector<std::shared_ptr<CudaDwabPreparedFrame>> prepared;
    std::vector<int> prepared_slot;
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
    int upload_cursor = 0;
    DWORD parent_pid = 0;
    HANDLE parent_process = nullptr;
    D3D12SharedTextureRing::OutputFormat output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
};

State g;

int WrapFrame(int frame)
{
    const int total = static_cast<int>(g.probe.files.size());
    if (total <= 0)
        return 0;
    const int wrapped = frame % total;
    return wrapped < 0 ? wrapped + total : wrapped;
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
    return std::min<int>(total, std::max<int>(1, static_cast<int>(g.ring.SlotCount()) - 4));
}

int PrepareWindowSize()
{
    const int total = static_cast<int>(g.states.size());
    if (total <= 0)
        return 0;
    return std::min<int>(total, std::max<int>(ActiveWindowSize(), kPrepareAheadFrames));
}

dwab_stream::TextureFormat ProtocolTextureFormat()
{
    return g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u
        ? dwab_stream::TextureFormat::Bc6u
        : dwab_stream::TextureFormat::Rgba16Float;
}

const wchar_t* OutputFormatName()
{
    return g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u ? L"bc6u" : L"rgba16f";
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
        if (g.slot_to_frame[slot] == -1)
        {
            g.slot_to_frame[slot] = kReservedSlot;
            return static_cast<int>(slot);
        }
    }

    for (size_t slot = 0; slot < g.slot_to_frame.size(); ++slot)
    {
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
    g.shared->frame_count = static_cast<uint32_t>(g.probe.files.size());
    g.shared->slot_count = static_cast<uint32_t>(std::min<size_t>(g.ring.SlotCount(), dwab_stream::kMaxSlots));
    g.shared->direct_gpu_textures = 3u;
    g.shared->state = static_cast<uint32_t>(dwab_stream::StreamState::Caching);
    g.shared->texture_format = static_cast<uint32_t>(ProtocolTextureFormat());
    g.shared->compression_flags = g.output_format == D3D12SharedTextureRing::OutputFormat::Bc6u ? 1u : 0u;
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
    out.ready = (info.ready && IsFrameInActiveWindow(info.frame_index)) ? 1u : 0u;
    out.upload_serial = info.upload_serial;
    CopyWideTruncated(out.shared_texture_name, dwab_stream::kMaxNameChars, info.shared_name);
}

void PublishStats(dwab_stream::StreamState state)
{
    if (!g.shared)
        return;
    ++g.shared->present_serial;
    int resident = 0;
    for (size_t i = 0; i < g.ring.SlotCount() && i < dwab_stream::kMaxSlots; ++i)
    {
        PublishSlot(i);
        if (g.shared->slots[i].ready)
            ++resident;
    }
    g.shared->state = static_cast<uint32_t>(state);
    g.shared->uploads = g.ring.UploadCount();
    g.shared->prepares = static_cast<uint64_t>(g.prepares.load());
    g.shared->current_frame = g.current.load();
    g.shared->resident_count = resident;
    g.shared->active_window = static_cast<int32_t>(ActiveWindowSize());
    g.shared->last_prepare_ms = g.last_prepare_ms.load();
    g.shared->last_upload_ms = g.ring.LastUploadMs();
    ++g.shared->present_serial;
}

int FindPrepareJobLocked()
{
    const int total = static_cast<int>(g.states.size());
    const int start = RequestedFrame();
    const int window = PrepareWindowSize();
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        if (g.states[static_cast<size_t>(frame)] == Missing)
        {
            g.states[static_cast<size_t>(frame)] = Preparing;
            return frame;
        }
    }
    return -1;
}

void PrepareWorker()
{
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
                g.free_slots.push_back(slot_id);
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
        }

        std::wstring error;
        const bool ok = PrepareDwabFrameCudaInput(g.probe.files[static_cast<size_t>(frame_index)], 1, *frame, error);
        {
            std::scoped_lock lock(g.mutex);
            if (ok)
            {
                g.last_prepare_ms = frame->prepare_ms;
                g.prepared[static_cast<size_t>(frame_index)] = frame;
                g.prepared_slot[static_cast<size_t>(frame_index)] = slot_id;
                g.states[static_cast<size_t>(frame_index)] = Prepared;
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

int FindUploadJobLocked()
{
    const int total = static_cast<int>(g.states.size());
    const int start = RequestedFrame();
    const int window = ActiveWindowSize();
    for (int offset = 0; offset < window; ++offset)
    {
        const int frame = WrapFrame(start + offset);
        if (g.states[static_cast<size_t>(frame)] == Prepared)
        {
            g.states[static_cast<size_t>(frame)] = Uploading;
            return frame;
        }
    }
    return -1;
}

void UploadWorker()
{
    while (!g.stop.load())
    {
        int frame_index = -1;
        int prep_slot = -1;
        int ring_slot_id = -1;
        std::shared_ptr<CudaDwabPreparedFrame> frame;
        {
            std::unique_lock lock(g.mutex);
            g.cv.wait_for(lock, std::chrono::milliseconds(10), [] {
                return g.stop.load() || std::any_of(g.states.begin(), g.states.end(), [](uint8_t s) { return s == Prepared; });
            });
            if (g.stop.load())
                return;
            frame_index = FindUploadJobLocked();
            if (frame_index < 0)
                continue;
            ring_slot_id = AcquireUploadSlotLocked(frame_index);
            if (ring_slot_id < 0)
            {
                g.states[static_cast<size_t>(frame_index)] = Prepared;
                continue;
            }
            frame = g.prepared[static_cast<size_t>(frame_index)];
            prep_slot = g.prepared_slot[static_cast<size_t>(frame_index)];
            g.prepared[static_cast<size_t>(frame_index)].reset();
            g.prepared_slot[static_cast<size_t>(frame_index)] = -1;
        }

        const size_t ring_slot = static_cast<size_t>(ring_slot_id);
        std::wstring error;
        const bool ok = frame && g.ring.UploadPreparedCudaToSlot(ring_slot, frame_index, *frame, error);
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
                            g.states[static_cast<size_t>(old_frame)] = Missing;
                    }
                    g.slot_to_frame[ring_slot] = frame_index;
                }
                if (frame_index >= 0 && frame_index < static_cast<int>(g.frame_to_slot.size()))
                    g.frame_to_slot[static_cast<size_t>(frame_index)] = static_cast<int>(ring_slot);
                g.states[static_cast<size_t>(frame_index)] = Resident;
                ++g.uploads;
                g.current = frame_index;
                PublishSlot(ring_slot);
            }
            else
            {
                if (ring_slot < g.slot_to_frame.size())
                    g.slot_to_frame[ring_slot] = -1;
                g.states[static_cast<size_t>(frame_index)] = Missing;
                std::wcerr << L"d3d12 upload failed " << frame_index << L": " << error << L"\n";
            }
            if (prep_slot >= 0)
                g.free_slots.push_back(prep_slot);
        }
        g.free_cv.notify_one();
    }
}
}

int wmain(int argc, wchar_t** argv)
{
    timeBeginPeriod(1);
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
        else if (arg == L"--bc6u")
        {
            g.output_format = D3D12SharedTextureRing::OutputFormat::Bc6u;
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
        else if (!serve)
        {
            max_frames = std::max(1, _wtoi(argv[i]));
        }
    }

    std::wcerr << L"dwab d3d12 streamer starting folder=" << folder.wstring()
               << L" serve=" << (serve ? L"true" : L"false")
               << L" format=" << OutputFormatName()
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
               << L" size=" << g.probe.first_frame.width << L"x" << g.probe.first_frame.height << L"\n";

    const std::wstring stream_name = MakeStreamName(folder);
    const size_t ring_slots = std::min<size_t>(kRingSlots, std::max<size_t>(1, g.probe.files.size()));
    std::wcerr << L"initializing d3d12 ring metadata slots=" << ring_slots
               << L" format=" << OutputFormatName() << L"...\n";
    if (!g.ring.Initialize(g.probe.first_frame.width, g.probe.first_frame.height, ring_slots, stream_name, g.output_format, error))
    {
        std::wcerr << L"d3d12 ring failed: " << error << L"\n";
        return 3;
    }
    std::wcerr << L"d3d12 ring metadata ok\n";
    std::wcerr << L"publishing shared stream " << stream_name << L"...\n";
    if (!InitShared(stream_name, folder, error))
    {
        std::wcerr << L"shared state failed: " << error << L"\n";
        return 4;
    }
    std::wcerr << L"shared stream published\n";

    g.states.assign(g.probe.files.size(), Missing);
    g.frame_to_slot.assign(g.probe.files.size(), -1);
    g.slot_to_frame.assign(g.ring.SlotCount(), -1);
    g.prepared.resize(g.probe.files.size());
    g.prepared_slot.assign(g.probe.files.size(), -1);
    for (int i = 0; i < kPrepareSlots; ++i)
    {
        g.slots.push_back(std::make_shared<CudaDwabPreparedFrame>());
        g.free_slots.push_back(i);
    }

    std::wcout << L"dwab d3d12 stream shared memory: " << stream_name << L"\n";
    std::wcout << L"shared textures: " << ring_slots << L" size=" << g.probe.first_frame.width << L"x" << g.probe.first_frame.height << L"\n";

    std::vector<std::thread> workers;
    for (int i = 0; i < kPrepareWorkers; ++i)
        workers.emplace_back(PrepareWorker);
    std::thread uploader(UploadWorker);

    const auto started = std::chrono::steady_clock::now();
    int last_report = -1;
    uint64_t last_request_serial = g.shared ? g.shared->request_serial : 0;
    while (!g.stop.load())
    {
        if (g.parent_process && WaitForSingleObject(g.parent_process, 0) == WAIT_OBJECT_0)
        {
            std::wcerr << L"parent process exited; shutting down sidecar\n";
            break;
        }

        const uint64_t request_serial = g.shared ? g.shared->request_serial : last_request_serial;
        if (request_serial != last_request_serial)
        {
            last_request_serial = request_serial;
            g.cv.notify_all();
            g.free_cv.notify_all();
        }

        const int uploaded = g.uploads.load();
        PublishStats(dwab_stream::StreamState::Caching);
        if (uploaded != last_report && (uploaded % 30) == 0)
        {
            last_report = uploaded;
            std::wcout << L"uploaded=" << uploaded
                       << L" prepares=" << g.prepares.load()
                       << L" prepMs=" << g.last_prepare_ms.load()
                       << L" uploadMs=" << g.ring.LastUploadMs()
                       << L" reconstructMs=" << g.ring.LastReconstructMs()
                       << L" cudaCopyMs=" << g.ring.LastCudaCopyMs()
                       << L" bc6GpuWaitMs=" << g.ring.LastBc6DispatchMs()
                       << L"\n";
        }
        if (!serve && uploaded >= std::min<int>(max_frames, static_cast<int>(g.probe.files.size())))
            break;
        std::this_thread::sleep_for(serve ? std::chrono::milliseconds(2) : std::chrono::milliseconds(10));
        if (!serve && std::chrono::steady_clock::now() - started > std::chrono::minutes(5))
            break;
    }

    g.stop = true;
    g.cv.notify_all();
    g.free_cv.notify_all();
    for (auto& worker : workers)
        worker.join();
    uploader.join();
    PublishStats(dwab_stream::StreamState::Stopped);
    ShutdownShared();
    g.ring.Shutdown();
    if (g.parent_process)
    {
        CloseHandle(g.parent_process);
        g.parent_process = nullptr;
    }
    timeEndPeriod(1);
    return 0;
}
