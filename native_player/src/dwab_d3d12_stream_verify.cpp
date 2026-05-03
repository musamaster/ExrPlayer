#include "dwab_stream_protocol.h"

#include <windows.h>
#include <mmsystem.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
struct Options
{
    std::filesystem::path folder = L"E:\\ExrPlayer\\TestFootage\\Front";
    std::wstring stream_leaf = L"Front";
    std::filesystem::path log_path = L"E:\\ExrPlayer\\d3d12_stream_verify.csv";
    int frames = 240;
    int fps = 60;
    int warmup_ms = 5000;
    int warmup_prepares = 0;
    int start_frame = 0;
    int sample_every = 30;
    int sidecar_slots = 0;
    int sidecar_prepare_workers = 0;
    int sidecar_prepare_slots = 0;
    bool sidecar_bc6u = false;
    bool hold_on_miss = false;
    bool launch_sidecar = true;
};

struct SharedView
{
    HANDLE mapping = nullptr;
    dwab_stream::SharedState* shared = nullptr;

    ~SharedView()
    {
        if (shared)
            UnmapViewOfFile(shared);
        if (mapping)
            CloseHandle(mapping);
    }
};

struct ProcessHandle
{
    HANDLE process = nullptr;

    ~ProcessHandle()
    {
        if (process)
            CloseHandle(process);
    }
};

std::wstring HresultMessage(const wchar_t* stage, HRESULT hr)
{
    std::wstringstream ss;
    ss << stage << L" failed hr=0x" << std::hex << static_cast<unsigned long>(hr);
    return ss.str();
}

std::wstring NormalizeStreamName(const std::wstring& raw)
{
    if (raw.find(L'\\') != std::wstring::npos)
        return raw;
    return L"Local\\DwabStreamD3D12_v2_" + raw;
}

std::wstring Quote(const std::wstring& text)
{
    return L"\"" + text + L"\"";
}

std::filesystem::path ExeDirectory()
{
    std::wstring path(MAX_PATH, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    while (length == path.size())
    {
        path.resize(path.size() * 2, L'\0');
        length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    }
    path.resize(length);
    return std::filesystem::path(path).parent_path();
}

uint32_t Align256(uint32_t value)
{
    return (value + 255u) & ~255u;
}

uint64_t Fnv1a64(const uint8_t* data, size_t size)
{
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i)
    {
        hash ^= data[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string NarrowAscii(const std::wstring& text)
{
    std::string out;
    out.reserve(text.size());
    for (wchar_t ch : text)
        out.push_back(ch >= 0 && ch < 128 ? static_cast<char>(ch) : '?');
    return out;
}

D3D12_RESOURCE_BARRIER Transition(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

const wchar_t* StateName(uint32_t state)
{
    switch (static_cast<dwab_stream::StreamState>(state))
    {
    case dwab_stream::StreamState::Starting: return L"starting";
    case dwab_stream::StreamState::Caching: return L"caching";
    case dwab_stream::StreamState::Playing: return L"playing";
    case dwab_stream::StreamState::Stopped: return L"stopped";
    case dwab_stream::StreamState::Error: return L"error";
    default: return L"unknown";
    }
}

int WrapFrame(int frame, int total)
{
    if (total <= 0)
        return 0;
    const int wrapped = frame % total;
    return wrapped < 0 ? wrapped + total : wrapped;
}

int ForwardDistance(int from_frame, int to_frame, int total)
{
    if (total <= 0)
        return 0;
    return (WrapFrame(to_frame, total) - WrapFrame(from_frame, total) + total) % total;
}

bool IsFrameInWindow(int requested, int frame, int total, int window)
{
    return window > 0 && ForwardDistance(requested, frame, total) < window;
}

int FindReadySlot(const dwab_stream::SharedState& shared, int frame)
{
    const uint32_t slot_count = std::min<uint32_t>(shared.slot_count, dwab_stream::kMaxSlots);
    for (uint32_t i = 0; i < slot_count; ++i)
    {
        const auto& slot = shared.slots[i];
        if (slot.ready && slot.frame_index == frame && slot.shared_texture_name[0])
            return static_cast<int>(i);
    }
    return -1;
}

int CountOutOfWindowReady(const dwab_stream::SharedState& shared)
{
    int count = 0;
    const int total = static_cast<int>(shared.frame_count);
    const int window = shared.active_window > 0 ? shared.active_window : static_cast<int>(shared.slot_count);
    const uint32_t slot_count = std::min<uint32_t>(shared.slot_count, dwab_stream::kMaxSlots);
    for (uint32_t i = 0; i < slot_count; ++i)
    {
        const auto& slot = shared.slots[i];
        if (slot.ready && !IsFrameInWindow(shared.requested_frame, slot.frame_index, total, window))
            ++count;
    }
    return count;
}

bool ParseOptions(int argc, wchar_t** argv, Options& options)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--attach")
        {
            options.launch_sidecar = false;
        }
        else if (arg == L"--folder" && i + 1 < argc)
        {
            options.folder = argv[++i];
            options.stream_leaf = options.folder.filename().wstring();
        }
        else if (arg == L"--stream" && i + 1 < argc)
        {
            options.stream_leaf = argv[++i];
        }
        else if (arg == L"--frames" && i + 1 < argc)
        {
            options.frames = std::max(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--fps" && i + 1 < argc)
        {
            options.fps = std::max(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--warmup-ms" && i + 1 < argc)
        {
            options.warmup_ms = std::max(0, _wtoi(argv[++i]));
        }
        else if (arg == L"--warmup-prepares" && i + 1 < argc)
        {
            options.warmup_prepares = std::max(0, _wtoi(argv[++i]));
        }
        else if (arg == L"--start-frame" && i + 1 < argc)
        {
            options.start_frame = std::max(0, _wtoi(argv[++i]));
        }
        else if (arg == L"--sample-every" && i + 1 < argc)
        {
            options.sample_every = std::max(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--sidecar-slots" && i + 1 < argc)
        {
            options.sidecar_slots = std::max(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--sidecar-prepare-workers" && i + 1 < argc)
        {
            options.sidecar_prepare_workers = std::max(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--sidecar-prepare-slots" && i + 1 < argc)
        {
            options.sidecar_prepare_slots = std::max(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--sidecar-bc6u")
        {
            options.sidecar_bc6u = true;
        }
        else if (arg == L"--hold-on-miss")
        {
            options.hold_on_miss = true;
        }
        else if (arg == L"--log" && i + 1 < argc)
        {
            options.log_path = argv[++i];
        }
        else if (arg == L"--help" || arg == L"-h")
        {
            std::wcout
                << L"Usage: dwab_d3d12_stream_verify [--folder path] [--stream Front] [--attach]\n"
                << L"                                 [--frames N] [--fps N] [--warmup-ms N]\n"
                << L"                                 [--warmup-prepares N] [--start-frame N]\n"
                << L"                                 [--sample-every N]\n"
                << L"                                 [--log path]\n"
                << L"                                 [--sidecar-slots N] [--sidecar-prepare-workers N]\n"
                << L"                                 [--sidecar-prepare-slots N] [--sidecar-bc6u]\n"
                << L"                                 [--hold-on-miss]\n";
            return false;
        }
        else if (arg.size() > 2 && arg[0] == L'-' && arg[1] == L'-')
        {
            std::wcerr << L"Unknown option: " << arg << L"\n";
            return false;
        }
        else
        {
            options.folder = arg;
            options.stream_leaf = options.folder.filename().wstring();
        }
    }
    if (options.stream_leaf.empty())
        options.stream_leaf = L"Front";
    return true;
}

bool LaunchSidecar(const Options& options, ProcessHandle& out_process, std::wstring& error)
{
    const std::filesystem::path sidecar = ExeDirectory() / L"dwab_d3d12_streamer.exe";
    std::wstring command = Quote(sidecar.wstring()) + L" " + Quote(options.folder.wstring()) + L" --serve";
    if (options.sidecar_slots > 0)
        command += L" --slots " + std::to_wstring(options.sidecar_slots);
    if (options.sidecar_prepare_workers > 0)
        command += L" --prepare-workers " + std::to_wstring(options.sidecar_prepare_workers);
    if (options.sidecar_prepare_slots > 0)
        command += L" --prepare-slots " + std::to_wstring(options.sidecar_prepare_slots);
    if (options.sidecar_bc6u)
        command += L" --bc6u";

    STARTUPINFOW startup {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process {};
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    if (!CreateProcessW(
            nullptr,
            mutable_command.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &startup,
            &process))
    {
        error = L"CreateProcessW sidecar failed error=" + std::to_wstring(GetLastError());
        return false;
    }
    CloseHandle(process.hThread);
    out_process.process = process.hProcess;
    return true;
}

bool OpenSharedStream(const std::wstring& stream_name, int timeout_ms, SharedView& out_view, std::wstring& error)
{
    const auto started = std::chrono::steady_clock::now();
    while (true)
    {
        HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, stream_name.c_str());
        if (mapping)
        {
            auto* shared = static_cast<dwab_stream::SharedState*>(
                MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(dwab_stream::SharedState)));
            if (!shared)
            {
                CloseHandle(mapping);
                error = L"MapViewOfFile failed error=" + std::to_wstring(GetLastError());
                return false;
            }
            if (shared->magic != dwab_stream::kMagic || shared->version != dwab_stream::kVersion)
            {
                UnmapViewOfFile(shared);
                CloseHandle(mapping);
                error = L"DWAB stream protocol mismatch.";
                return false;
            }
            out_view.mapping = mapping;
            out_view.shared = shared;
            return true;
        }

        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count() > timeout_ms)
        {
            error = L"Timed out opening stream mapping " + stream_name +
                L" error=" + std::to_wstring(GetLastError());
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

bool ReadStableSnapshot(const dwab_stream::SharedState* shared, dwab_stream::SharedState& out, int timeout_ms)
{
    const auto started = std::chrono::steady_clock::now();
    while (true)
    {
        const uint64_t before = shared->present_serial;
        if ((before & 1ull) == 0)
        {
            out = *shared;
            MemoryBarrier();
            const uint64_t after = shared->present_serial;
            if (before == after && (after & 1ull) == 0)
                return true;
        }

        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count() > timeout_ms)
        {
            return false;
        }
        Sleep(0);
    }
}

class D3D12TextureSampler
{
public:
    bool Initialize(std::wstring& error)
    {
        ComPtr<IDXGIFactory6> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateDXGIFactory1", hr);
            return false;
        }

        ComPtr<IDXGIAdapter1> chosen;
        for (UINT index = 0;; ++index)
        {
            ComPtr<IDXGIAdapter1> adapter;
            hr = factory->EnumAdapters1(index, adapter.GetAddressOf());
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(hr))
                continue;

            DXGI_ADAPTER_DESC1 desc {};
            adapter->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                continue;
            if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), nullptr)))
            {
                chosen = adapter;
                break;
            }
        }

        hr = D3D12CreateDevice(chosen.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3D12CreateDevice", hr);
            return false;
        }

        D3D12_COMMAND_QUEUE_DESC queue_desc {};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommandQueue", hr);
            return false;
        }
        hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommandAllocator", hr);
            return false;
        }
        hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr, IID_PPV_ARGS(list_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommandList", hr);
            return false;
        }
        list_->Close();

        hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateFence", hr);
            return false;
        }
        fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fence_event_)
        {
            error = L"CreateEventW fence failed.";
            return false;
        }
        return true;
    }

    bool Sample(
        const wchar_t* texture_name,
        uint32_t texture_width,
        uint32_t texture_height,
        uint64_t& out_hash,
        uint32_t& out_nonzero_words,
        std::wstring& error)
    {
        if (!texture_name || !texture_name[0])
        {
            error = L"Ready slot has no shared texture name.";
            return false;
        }

        ComPtr<ID3D12Resource> texture;
        if (!OpenTexture(texture_name, texture, error))
            return false;

        constexpr uint32_t sample_width = 128;
        constexpr uint32_t sample_height = 16;
        const uint32_t width = std::min<uint32_t>(sample_width, std::max<uint32_t>(1, texture_width));
        const uint32_t height = std::min<uint32_t>(sample_height, std::max<uint32_t>(1, texture_height));
        const uint32_t left = texture_width > width ? (texture_width - width) / 2 : 0;
        const uint32_t top = texture_height > height ? (texture_height - height) / 2 : 0;
        const uint32_t bytes_per_pixel = 8;
        const uint32_t row_pitch = Align256(width * bytes_per_pixel);
        const uint64_t buffer_size = static_cast<uint64_t>(row_pitch) * height;

        if (!readback_ || readback_size_ < buffer_size)
        {
            D3D12_HEAP_PROPERTIES heap {};
            heap.Type = D3D12_HEAP_TYPE_READBACK;

            D3D12_RESOURCE_DESC desc {};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = buffer_size;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            HRESULT hr = device_->CreateCommittedResource(
                &heap,
                D3D12_HEAP_FLAG_NONE,
                &desc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(readback_.ReleaseAndGetAddressOf()));
            if (FAILED(hr))
            {
                error = HresultMessage(L"CreateCommittedResource(readback)", hr);
                return false;
            }
            readback_size_ = buffer_size;
        }

        HRESULT hr = allocator_->Reset();
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandAllocator Reset", hr);
            return false;
        }
        hr = list_->Reset(allocator_.Get(), nullptr);
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandList Reset", hr);
            return false;
        }

        D3D12_RESOURCE_BARRIER to_copy = Transition(texture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list_->ResourceBarrier(1, &to_copy);

        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = readback_.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        dst.PlacedFootprint.Footprint.Width = width;
        dst.PlacedFootprint.Footprint.Height = height;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = row_pitch;

        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = texture.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;

        D3D12_BOX box {};
        box.left = left;
        box.top = top;
        box.front = 0;
        box.right = left + width;
        box.bottom = top + height;
        box.back = 1;
        list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);

        D3D12_RESOURCE_BARRIER to_common = Transition(texture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list_->ResourceBarrier(1, &to_common);

        hr = list_->Close();
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandList Close", hr);
            return false;
        }

        ID3D12CommandList* lists[] = { list_.Get() };
        queue_->ExecuteCommandLists(1, lists);
        if (!WaitForGpu(error))
            return false;

        uint8_t* mapped = nullptr;
        D3D12_RANGE read_range { 0, static_cast<SIZE_T>(buffer_size) };
        hr = readback_->Map(0, &read_range, reinterpret_cast<void**>(&mapped));
        if (FAILED(hr) || !mapped)
        {
            error = HresultMessage(L"Readback Map", hr);
            return false;
        }

        out_hash = Fnv1a64(mapped, static_cast<size_t>(buffer_size));
        out_nonzero_words = 0;
        const uint16_t* words = reinterpret_cast<const uint16_t*>(mapped);
        const size_t word_count = static_cast<size_t>(buffer_size / sizeof(uint16_t));
        for (size_t i = 0; i < word_count; ++i)
        {
            if (words[i] != 0)
                ++out_nonzero_words;
        }

        D3D12_RANGE write_range { 0, 0 };
        readback_->Unmap(0, &write_range);
        return true;
    }

private:
    bool OpenTexture(const wchar_t* texture_name, ComPtr<ID3D12Resource>& out_texture, std::wstring& error)
    {
        const std::wstring name = texture_name;
        auto found = textures_.find(name);
        if (found != textures_.end())
        {
            out_texture = found->second;
            return true;
        }

        HANDLE shared_handle = nullptr;
        HRESULT hr = device_->OpenSharedHandleByName(texture_name, GENERIC_ALL, &shared_handle);
        if (FAILED(hr) || !shared_handle)
        {
            error = HresultMessage(L"OpenSharedHandleByName", hr);
            return false;
        }

        ComPtr<ID3D12Resource> texture;
        hr = device_->OpenSharedHandle(shared_handle, IID_PPV_ARGS(texture.GetAddressOf()));
        CloseHandle(shared_handle);
        if (FAILED(hr) || !texture)
        {
            error = HresultMessage(L"OpenSharedHandle(texture)", hr);
            return false;
        }
        textures_[name] = texture;
        out_texture = texture;
        return true;
    }

    bool WaitForGpu(std::wstring& error)
    {
        const uint64_t value = ++fence_value_;
        HRESULT hr = queue_->Signal(fence_.Get(), value);
        if (FAILED(hr))
        {
            error = HresultMessage(L"Fence Signal", hr);
            return false;
        }
        if (fence_->GetCompletedValue() < value)
        {
            hr = fence_->SetEventOnCompletion(value, fence_event_);
            if (FAILED(hr))
            {
                error = HresultMessage(L"SetEventOnCompletion", hr);
                return false;
            }
            WaitForSingleObject(fence_event_, INFINITE);
        }
        return true;
    }

    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12Resource> readback_;
    uint64_t readback_size_ = 0;
    uint64_t fence_value_ = 0;
    HANDLE fence_event_ = nullptr;
    std::map<std::wstring, ComPtr<ID3D12Resource>> textures_;
};

void RequestFrame(dwab_stream::SharedState& shared, int frame)
{
    if (shared.requested_frame != frame)
    {
        shared.requested_frame = frame;
        ++shared.request_serial;
    }
}
}

int wmain(int argc, wchar_t** argv)
{
    timeBeginPeriod(1);

    Options options;
    if (!ParseOptions(argc, argv, options))
        return 1;

    std::wstring error;
    ProcessHandle sidecar;
    if (options.launch_sidecar)
    {
        if (!LaunchSidecar(options, sidecar, error))
        {
            std::wcerr << error << L"\n";
            return 2;
        }
        std::wcout << L"launched sidecar pid=" << GetProcessId(sidecar.process) << L"\n";
    }

    const std::wstring stream_name = NormalizeStreamName(options.stream_leaf);
    SharedView view;
    if (!OpenSharedStream(stream_name, 15000, view, error))
    {
        std::wcerr << error << L"\n";
        return 3;
    }

    D3D12TextureSampler sampler;
    if (!sampler.Initialize(error))
    {
        std::wcerr << error << L"\n";
        return 4;
    }

    std::ofstream log(options.log_path, std::ios::binary);
    log << "sample,target,ready,slot,resident,activeWindow,outOfWindow,prepares,uploads,prepMs,uploadMs,waitMs,presentSerial,requestSerial,uploadSerial,sampled,hash,nonzeroWords,error\n";

    auto* shared = view.shared;
    dwab_stream::SharedState snapshot {};
    ReadStableSnapshot(shared, snapshot, 1000);
    std::wcout << L"stream=" << stream_name
               << L" sequence=\"" << snapshot.sequence_path << L"\""
               << L" size=" << snapshot.width << L"x" << snapshot.height
               << L" frames=" << snapshot.frame_count
               << L" slots=" << snapshot.slot_count
               << L" state=" << StateName(snapshot.state)
               << L"\n";

    RequestFrame(*shared, options.start_frame);
    const auto warmup_started = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - warmup_started).count() < options.warmup_ms)
    {
        ReadStableSnapshot(shared, snapshot, 100);
        const bool resident_ready = snapshot.resident_count >= std::max(1, snapshot.active_window);
        const bool prepares_ready = options.warmup_prepares <= 0 ||
            snapshot.prepares >= static_cast<uint64_t>(options.warmup_prepares);
        if (resident_ready && prepares_ready)
            break;
        DWORD exit_code = STILL_ACTIVE;
        if (sidecar.process && GetExitCodeProcess(sidecar.process, &exit_code) && exit_code != STILL_ACTIVE)
        {
            std::wcerr << L"sidecar exited during warmup code=" << exit_code << L"\n";
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    ReadStableSnapshot(shared, snapshot, 1000);
    std::wcout << L"warmup resident=" << snapshot.resident_count
               << L"/" << snapshot.active_window
               << L" prepares=" << snapshot.prepares
               << L" uploads=" << snapshot.uploads
               << L" prepMs=" << snapshot.last_prepare_ms
               << L" uploadMs=" << snapshot.last_upload_ms
               << L"\n";

    int misses = 0;
    int black_samples = 0;
    int sample_errors = 0;
    int resident_outside_active = 0;
    int max_wait_ms = 0;
    const int frame_count = std::max<int>(1, static_cast<int>(snapshot.frame_count));
    int playback_frame = WrapFrame(options.start_frame - 1, frame_count);
    const double frame_ms = 1000.0 / static_cast<double>(std::max(1, options.fps));
    auto next_tick = std::chrono::steady_clock::now();

    for (int sample_index = 0; sample_index < options.frames; ++sample_index)
    {
        const int target = options.hold_on_miss
            ? WrapFrame(playback_frame + 1, frame_count)
            : WrapFrame(options.start_frame + sample_index, frame_count);
        ReadStableSnapshot(shared, snapshot, 1000);
        const uint64_t publish_before = snapshot.present_serial;
        RequestFrame(*shared, target);

        const auto request_started = std::chrono::steady_clock::now();
        int slot_index = -1;
        while (true)
        {
            ReadStableSnapshot(shared, snapshot, 100);
            slot_index = FindReadySlot(snapshot, target);
            if (slot_index >= 0)
                break;
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - request_started).count() > 250)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        const int wait_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - request_started).count());
        max_wait_ms = std::max(max_wait_ms, wait_ms);

        dwab_stream::SharedState publish_snapshot = snapshot;
        const auto publish_wait_started = std::chrono::steady_clock::now();
        while (publish_snapshot.present_serial == publish_before &&
               std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - publish_wait_started).count() < 20)
        {
            ReadStableSnapshot(shared, publish_snapshot, 100);
            if (publish_snapshot.present_serial != publish_before)
                break;
            Sleep(0);
        }
        const int out_of_window = CountOutOfWindowReady(publish_snapshot);
        resident_outside_active += out_of_window;
        uint64_t hash = 0;
        uint32_t nonzero_words = 0;
        std::wstring sample_error;
        bool sampled = false;
        uint64_t upload_serial = 0;
        if (slot_index >= 0)
        {
            const auto& slot = snapshot.slots[slot_index];
            upload_serial = slot.upload_serial;
            if ((sample_index % options.sample_every) == 0)
            {
                sampled = sampler.Sample(
                    slot.shared_texture_name,
                    snapshot.width,
                    snapshot.height,
                    hash,
                    nonzero_words,
                    sample_error);
                if (!sampled)
                    ++sample_errors;
                else if (nonzero_words == 0)
                    ++black_samples;
            }
        }
        else
        {
            ++misses;
            sample_error = L"target frame was not resident within 250ms";
        }

        if (options.hold_on_miss && slot_index >= 0)
            playback_frame = target;

        std::string narrow_error = NarrowAscii(sample_error);
        log << sample_index << ','
            << target << ','
            << (slot_index >= 0 ? 1 : 0) << ','
            << slot_index << ','
            << snapshot.resident_count << ','
            << snapshot.active_window << ','
            << out_of_window << ','
            << snapshot.prepares << ','
            << snapshot.uploads << ','
            << snapshot.last_prepare_ms << ','
            << snapshot.last_upload_ms << ','
            << wait_ms << ','
            << snapshot.present_serial << ','
            << snapshot.request_serial << ','
            << upload_serial << ','
            << (sampled ? 1 : 0) << ','
            << hash << ','
            << nonzero_words << ','
            << '"' << narrow_error << '"' << '\n';

        if (wait_ms > static_cast<int>(frame_ms * 1.5))
            ++misses;

        if ((sample_index % 30) == 0)
        {
            std::wcout << L"sample=" << sample_index
                       << L" target=" << target
                       << L" ready=" << (slot_index >= 0 ? L"yes" : L"no")
                       << L" resident=" << snapshot.resident_count << L"/" << snapshot.active_window
                       << L" waitMs=" << wait_ms
                       << L" hash=" << hash
                       << L" nonzero=" << nonzero_words
                       << L" stale=" << out_of_window
                       << L"\n";
        }

        next_tick += std::chrono::microseconds(static_cast<int>(frame_ms * 1000.0));
        std::this_thread::sleep_until(next_tick);
        if (std::chrono::steady_clock::now() > next_tick + std::chrono::milliseconds(250))
            next_tick = std::chrono::steady_clock::now();
    }

    log.close();
    std::wcout << L"summary frames=" << options.frames
               << L" misses=" << misses
               << L" blackSamples=" << black_samples
               << L" sampleErrors=" << sample_errors
               << L" residentOutsideActive=" << resident_outside_active
               << L" maxWaitMs=" << max_wait_ms
               << L" log=\"" << options.log_path.wstring() << L"\"\n";

    if (sidecar.process)
    {
        TerminateProcess(sidecar.process, 0);
    }
    timeEndPeriod(1);
    return (misses == 0 && black_samples == 0 && sample_errors == 0) ? 0 : 10;
}
