#include "dwab_stream_protocol.h"

#include <windows.h>
#include <mmsystem.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
constexpr uint32_t kBackBufferCount = 3;

struct Options
{
    std::filesystem::path folder = L"E:\\ExrPlayer\\TestFootage\\Front";
    std::wstring stream_leaf = L"Front";
    int fps = 60;
    bool launch_sidecar = true;
    std::wstring texture_format = L"bc6u";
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

std::wstring NormalizeStreamName(const std::wstring& raw)
{
    if (raw.find(L'\\') != std::wstring::npos)
        return raw;
    return L"Local\\DwabStreamD3D12_v2_" + raw;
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

int WrapFrame(int frame, int total)
{
    if (total <= 0)
        return 0;
    const int wrapped = frame % total;
    return wrapped < 0 ? wrapped + total : wrapped;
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
        else if (arg == L"--fps" && i + 1 < argc)
        {
            options.fps = std::max(1, _wtoi(argv[++i]));
        }
        else if (arg == L"--bc6u")
        {
            options.texture_format = L"bc6u";
        }
        else if (arg == L"--rgba16f")
        {
            options.texture_format = L"rgba16f";
        }
        else if ((arg == L"--format" || arg == L"--texture-format") && i + 1 < argc)
        {
            options.texture_format = argv[++i];
        }
        else if (arg == L"--help" || arg == L"-h")
        {
            std::wcout
                << L"Usage: dwab_d3d12_stream_player [--folder path] [--stream Front] [--attach] [--fps 60] [--format bc6u|rgba16f]\n"
                << L"Keys: Space play/pause, Left/Right step, Esc quit.\n";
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
    std::wstring command = Quote(sidecar.wstring()) + L" " + Quote(options.folder.wstring()) +
        L" --serve --format " + Quote(options.texture_format);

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
            error = L"Timed out opening stream mapping " + stream_name;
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

void RequestFrame(dwab_stream::SharedState& shared, int frame)
{
    if (shared.requested_frame != frame)
    {
        shared.requested_frame = frame;
        ++shared.request_serial;
    }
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

int CountContiguousReady(const dwab_stream::SharedState& shared, int start_frame, int max_count)
{
    const int total = std::max<int>(1, static_cast<int>(shared.frame_count));
    int count = 0;
    for (; count < max_count; ++count)
    {
        const int frame = WrapFrame(start_frame + count, total);
        if (FindReadySlot(shared, frame) < 0)
            break;
    }
    return count;
}

const wchar_t* TextureFormatName(uint32_t format)
{
    return format == static_cast<uint32_t>(dwab_stream::TextureFormat::Bc6u) ? L"bc6u" :
        format == static_cast<uint32_t>(dwab_stream::TextureFormat::Rgba16Float) ? L"rgba16f" : L"unknown";
}

class D3D12StreamRenderer
{
public:
    bool Initialize(HWND hwnd, std::wstring& error)
    {
        hwnd_ = hwnd;
        if (!CreateDevice(error)) return false;
        if (!CreateSwapChain(error)) return false;
        if (!CreateTargets(error)) return false;
        if (!CreatePipeline(error)) return false;
        if (!CreateSync(error)) return false;
        return true;
    }

    void Shutdown()
    {
        WaitForGpu();
        textures_.clear();
        for (auto& buffer : backbuffers_)
            buffer.Reset();
        swapchain_.Reset();
        queue_.Reset();
        device_.Reset();
        if (fence_event_)
        {
            CloseHandle(fence_event_);
            fence_event_ = nullptr;
        }
    }

    bool Resize(std::wstring& error)
    {
        if (!swapchain_)
            return true;

        RECT rc {};
        GetClientRect(hwnd_, &rc);
        const UINT width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
        const UINT height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
        if (width == backbuffer_width_ && height == backbuffer_height_)
            return true;

        WaitForGpu();
        for (auto& buffer : backbuffers_)
            buffer.Reset();
        rtv_heap_.Reset();
        std::fill(std::begin(frame_fence_values_), std::end(frame_fence_values_), 0);

        HRESULT hr = swapchain_->ResizeBuffers(kBackBufferCount, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
        if (FAILED(hr))
        {
            error = HresultMessage(L"ResizeBuffers", hr);
            return false;
        }
        backbuffer_width_ = width;
        backbuffer_height_ = height;
        return CreateRenderTargets(error);
    }

    bool RenderTexture(const wchar_t* texture_name, uint32_t width, uint32_t height, std::wstring& error)
    {
        ComPtr<ID3D12Resource> texture;
        if (!OpenTexture(texture_name, texture, error))
            return false;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv {};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Format = texture->GetDesc().Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(texture.Get(), &srv, srv_heap_->GetCPUDescriptorHandleForHeapStart());

        const UINT backbuffer_index = swapchain_->GetCurrentBackBufferIndex();
        WaitForFrame(backbuffer_index);

        HRESULT hr = allocators_[backbuffer_index]->Reset();
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandAllocator Reset", hr);
            return false;
        }
        hr = list_->Reset(allocators_[backbuffer_index].Get(), pipeline_.Get());
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandList Reset", hr);
            return false;
        }

        D3D12_RESOURCE_BARRIER barriers[2] {
            Transition(backbuffers_[backbuffer_index].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET),
            Transition(texture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
        };
        list_->ResourceBarrier(2, barriers);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = RtvHandle(backbuffer_index);
        const FLOAT clear[] = { 0.02f, 0.02f, 0.02f, 1.0f };
        list_->ClearRenderTargetView(rtv, clear, 0, nullptr);
        list_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

        RECT rc {};
        GetClientRect(hwnd_, &rc);
        const float client_width = static_cast<float>(std::max<LONG>(1, rc.right - rc.left));
        const float client_height = static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top));
        const float source_width = static_cast<float>(std::max<uint32_t>(1, width));
        const float source_height = static_cast<float>(std::max<uint32_t>(1, height));
        const float scale = std::min(client_width / source_width, client_height / source_height);
        const float draw_width = std::max(1.0f, source_width * scale);
        const float draw_height = std::max(1.0f, source_height * scale);
        D3D12_VIEWPORT viewport {};
        viewport.TopLeftX = (client_width - draw_width) * 0.5f;
        viewport.TopLeftY = (client_height - draw_height) * 0.5f;
        viewport.Width = draw_width;
        viewport.Height = draw_height;
        viewport.MaxDepth = 1.0f;
        D3D12_RECT scissor { 0, 0, std::max<LONG>(1, rc.right - rc.left), std::max<LONG>(1, rc.bottom - rc.top) };
        list_->RSSetViewports(1, &viewport);
        list_->RSSetScissorRects(1, &scissor);

        ID3D12DescriptorHeap* heaps[] = { srv_heap_.Get() };
        list_->SetDescriptorHeaps(1, heaps);
        list_->SetGraphicsRootSignature(root_signature_.Get());
        list_->SetGraphicsRootDescriptorTable(0, srv_heap_->GetGPUDescriptorHandleForHeapStart());
        list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list_->DrawInstanced(3, 1, 0, 0);

        std::swap(barriers[0].Transition.StateBefore, barriers[0].Transition.StateAfter);
        std::swap(barriers[1].Transition.StateBefore, barriers[1].Transition.StateAfter);
        list_->ResourceBarrier(2, barriers);

        hr = list_->Close();
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandList Close", hr);
            return false;
        }
        ID3D12CommandList* lists[] = { list_.Get() };
        queue_->ExecuteCommandLists(1, lists);
        swapchain_->Present(1, 0);
        SignalFrame(backbuffer_index);
        return true;
    }

    bool IsReady() const
    {
        return device_ && swapchain_ && pipeline_;
    }

private:
    bool CreateDevice(std::wstring& error)
    {
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateDXGIFactory1", hr);
            return false;
        }

        ComPtr<IDXGIAdapter1> chosen;
        for (UINT index = 0;; ++index)
        {
            ComPtr<IDXGIAdapter1> adapter;
            hr = factory_->EnumAdapters1(index, adapter.GetAddressOf());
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
        return true;
    }

    bool CreateSwapChain(std::wstring& error)
    {
        RECT rc {};
        GetClientRect(hwnd_, &rc);
        DXGI_SWAP_CHAIN_DESC1 desc {};
        desc.Width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
        desc.Height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = kBackBufferCount;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        ComPtr<IDXGISwapChain1> swapchain1;
        HRESULT hr = factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd_, &desc, nullptr, nullptr, swapchain1.GetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateSwapChainForHwnd", hr);
            return false;
        }
        swapchain1.As(&swapchain_);
        backbuffer_width_ = desc.Width;
        backbuffer_height_ = desc.Height;
        return true;
    }

    bool CreateRenderTargets(std::wstring& error)
    {
        D3D12_DESCRIPTOR_HEAP_DESC rtv_desc {};
        rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtv_desc.NumDescriptors = kBackBufferCount;
        HRESULT hr = device_->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(rtv_heap_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateDescriptorHeap(RTV)", hr);
            return false;
        }
        rtv_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        for (UINT i = 0; i < kBackBufferCount; ++i)
        {
            hr = swapchain_->GetBuffer(i, IID_PPV_ARGS(backbuffers_[i].GetAddressOf()));
            if (FAILED(hr))
            {
                error = HresultMessage(L"SwapChain GetBuffer", hr);
                return false;
            }
            device_->CreateRenderTargetView(backbuffers_[i].Get(), nullptr, RtvHandle(i));
        }
        return true;
    }

    bool CreateTargets(std::wstring& error)
    {
        if (!CreateRenderTargets(error))
            return false;

        D3D12_DESCRIPTOR_HEAP_DESC srv_desc {};
        srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srv_desc.NumDescriptors = 1;
        srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        HRESULT hr = device_->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(srv_heap_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateDescriptorHeap(SRV)", hr);
            return false;
        }

        for (UINT i = 0; i < kBackBufferCount; ++i)
        {
            hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocators_[i].GetAddressOf()));
            if (FAILED(hr))
            {
                error = HresultMessage(L"CreateCommandAllocator", hr);
                return false;
            }
        }
        return true;
    }

    bool CreatePipeline(std::wstring& error)
    {
        D3D12_DESCRIPTOR_RANGE range {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = 0;
        range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER parameter {};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        parameter.DescriptorTable.NumDescriptorRanges = 1;
        parameter.DescriptorTable.pDescriptorRanges = &range;

        D3D12_STATIC_SAMPLER_DESC sampler {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC root_desc {};
        root_desc.NumParameters = 1;
        root_desc.pParameters = &parameter;
        root_desc.NumStaticSamplers = 1;
        root_desc.pStaticSamplers = &sampler;
        root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> root_blob;
        ComPtr<ID3DBlob> root_error;
        HRESULT hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, root_blob.GetAddressOf(), root_error.GetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3D12SerializeRootSignature", hr);
            return false;
        }
        hr = device_->CreateRootSignature(0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(), IID_PPV_ARGS(root_signature_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateRootSignature", hr);
            return false;
        }

        constexpr const char* vertex_shader = R"(
struct VSOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut main(uint id : SV_VertexID)
{
    float2 pos[3] = { float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0) };
    float2 uv[3] = { float2(0.0, 1.0), float2(0.0, -1.0), float2(2.0, 1.0) };
    VSOut outv;
    outv.position = float4(pos[id], 0.0, 1.0);
    outv.uv = uv[id];
    return outv;
}
)";

        constexpr const char* pixel_shader = R"(
Texture2D<float4> frame_tex : register(t0);
SamplerState frame_sampler : register(s0);

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 c = frame_tex.Sample(frame_sampler, uv);
    return float4(saturate(c.rgb), 1.0);
}
)";

        ComPtr<ID3DBlob> vs;
        ComPtr<ID3DBlob> ps;
        ComPtr<ID3DBlob> shader_error;
        hr = D3DCompile(vertex_shader, strlen(vertex_shader), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, vs.GetAddressOf(), shader_error.ReleaseAndGetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3DCompile(VS)", hr);
            return false;
        }
        hr = D3DCompile(pixel_shader, strlen(pixel_shader), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, ps.GetAddressOf(), shader_error.ReleaseAndGetAddressOf());
        if (FAILED(hr))
        {
            error = HresultMessage(L"D3DCompile(PS)", hr);
            return false;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso {};
        pso.pRootSignature = root_signature_.Get();
        pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.RasterizerState.DepthClipEnable = TRUE;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 1;
        pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pso.SampleDesc.Count = 1;
        hr = device_->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(pipeline_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateGraphicsPipelineState", hr);
            return false;
        }

        hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), pipeline_.Get(), IID_PPV_ARGS(list_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommandList", hr);
            return false;
        }
        list_->Close();
        return true;
    }

    bool CreateSync(std::wstring& error)
    {
        HRESULT hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf()));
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

    D3D12_CPU_DESCRIPTOR_HANDLE RtvHandle(UINT index) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * rtv_stride_;
        return handle;
    }

    void WaitForGpu()
    {
        if (!queue_ || !fence_)
            return;
        const uint64_t value = ++fence_value_;
        if (FAILED(queue_->Signal(fence_.Get(), value)))
            return;
        if (fence_->GetCompletedValue() < value)
        {
            fence_->SetEventOnCompletion(value, fence_event_);
            WaitForSingleObject(fence_event_, INFINITE);
        }
    }

    void WaitForFrame(UINT backbuffer_index)
    {
        if (!fence_ || backbuffer_index >= kBackBufferCount)
            return;
        const uint64_t value = frame_fence_values_[backbuffer_index];
        if (value == 0 || fence_->GetCompletedValue() >= value)
            return;
        fence_->SetEventOnCompletion(value, fence_event_);
        WaitForSingleObject(fence_event_, INFINITE);
    }

    void SignalFrame(UINT backbuffer_index)
    {
        if (!queue_ || !fence_ || backbuffer_index >= kBackBufferCount)
            return;
        const uint64_t value = ++fence_value_;
        if (SUCCEEDED(queue_->Signal(fence_.Get(), value)))
            frame_fence_values_[backbuffer_index] = value;
    }

    HWND hwnd_ = nullptr;
    ComPtr<IDXGIFactory6> factory_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swapchain_;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    ComPtr<ID3D12DescriptorHeap> srv_heap_;
    ComPtr<ID3D12CommandAllocator> allocators_[kBackBufferCount];
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12RootSignature> root_signature_;
    ComPtr<ID3D12PipelineState> pipeline_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12Resource> backbuffers_[kBackBufferCount];
    std::map<std::wstring, ComPtr<ID3D12Resource>> textures_;
    UINT rtv_stride_ = 0;
    UINT backbuffer_width_ = 0;
    UINT backbuffer_height_ = 0;
    uint64_t fence_value_ = 0;
    uint64_t frame_fence_values_[kBackBufferCount] {};
    HANDLE fence_event_ = nullptr;
};

struct App
{
    Options options;
    ProcessHandle sidecar;
    SharedView stream;
    D3D12StreamRenderer renderer;
    dwab_stream::SharedState snapshot {};
    int current_frame = 0;
    bool playing = true;
    bool quit = false;
    int presented = 0;
    int misses = 0;
    int underruns = 0;
    std::chrono::steady_clock::time_point fps_started = std::chrono::steady_clock::now();
    double measured_fps = 0.0;
};

App* g_app = nullptr;

bool RenderFrame(int frame)
{
    if (!g_app || !g_app->stream.shared)
        return false;

    RequestFrame(*g_app->stream.shared, frame);
    ReadStableSnapshot(g_app->stream.shared, g_app->snapshot, 100);
    const int slot = FindReadySlot(g_app->snapshot, frame);
    if (slot < 0)
    {
        ++g_app->misses;
        return false;
    }

    std::wstring error;
    const auto& slot_state = g_app->snapshot.slots[slot];
    if (!g_app->renderer.RenderTexture(
            slot_state.shared_texture_name,
            g_app->snapshot.width,
            g_app->snapshot.height,
            error))
    {
        ++g_app->misses;
        std::wcerr << L"render failed frame=" << frame << L": " << error << L"\n";
        return false;
    }

    g_app->current_frame = frame;
    ++g_app->presented;
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(now - g_app->fps_started).count();
    if (elapsed >= 0.5)
    {
        g_app->measured_fps = static_cast<double>(g_app->presented) / elapsed;
        g_app->presented = 0;
        g_app->fps_started = now;
    }
    return true;
}

void RenderCurrentFrame()
{
    if (!g_app)
        return;
    RenderFrame(g_app->current_frame);
}

void UpdateTitle(HWND hwnd)
{
    if (!g_app)
        return;
    std::wstringstream title;
    title << L"D3D12 Sidecar Minimal Player  frame " << g_app->current_frame
          << L"  " << (g_app->playing ? L"playing" : L"paused")
          << L"  fps " << static_cast<int>(g_app->measured_fps + 0.5)
          << L"  fmt " << TextureFormatName(g_app->snapshot.texture_format)
          << L"  resident " << g_app->snapshot.resident_count << L"/" << g_app->snapshot.active_window
          << L"  misses " << g_app->misses
          << L"  underruns " << g_app->underruns;
    SetWindowTextW(hwnd, title.str().c_str());
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg)
    {
    case WM_KEYDOWN:
        if (!g_app)
            return 0;
        if (wparam == VK_ESCAPE)
        {
            g_app->quit = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (wparam == VK_SPACE)
        {
            g_app->playing = !g_app->playing;
            return 0;
        }
        if (wparam == VK_RIGHT)
        {
            const int total = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
            RenderFrame(WrapFrame(g_app->current_frame + 1, total));
            return 0;
        }
        if (wparam == VK_LEFT)
        {
            const int total = std::max<int>(1, static_cast<int>(g_app->snapshot.frame_count));
            RenderFrame(WrapFrame(g_app->current_frame - 1, total));
            return 0;
        }
        return 0;

    case WM_SIZE:
        if (g_app && g_app->renderer.IsReady() && wparam != SIZE_MINIMIZED)
        {
            std::wstring error;
            if (!g_app->renderer.Resize(error))
                std::wcerr << L"resize failed: " << error << L"\n";
            else
                RenderCurrentFrame();
        }
        return 0;

    case WM_DESTROY:
        if (g_app)
            g_app->quit = true;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}
}

int wmain(int argc, wchar_t** argv)
{
    timeBeginPeriod(1);

    App app;
    g_app = &app;
    if (!ParseOptions(argc, argv, app.options))
        return 1;

    std::wstring error;
    if (app.options.launch_sidecar)
    {
        if (!LaunchSidecar(app.options, app.sidecar, error))
        {
            std::wcerr << error << L"\n";
            return 2;
        }
        std::wcout << L"launched sidecar pid=" << GetProcessId(app.sidecar.process) << L"\n";
    }

    const std::wstring stream_name = NormalizeStreamName(app.options.stream_leaf);
    if (!OpenSharedStream(stream_name, 15000, app.stream, error))
    {
        std::wcerr << error << L"\n";
        return 3;
    }

    RequestFrame(*app.stream.shared, 0);
    const auto warmup_started = std::chrono::steady_clock::now();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - warmup_started).count() < 5000)
    {
        ReadStableSnapshot(app.stream.shared, app.snapshot, 100);
        const int warmup_target = std::min<int>(300, std::max<int>(1, app.snapshot.active_window));
        if (CountContiguousReady(app.snapshot, 0, warmup_target) >= warmup_target)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    WNDCLASSW wc {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DWAB_D3D12_STREAM_PLAYER";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"D3D12 Sidecar Minimal Player",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1280,
        720,
        nullptr,
        nullptr,
        wc.hInstance,
        nullptr);
    if (!hwnd)
    {
        std::wcerr << L"CreateWindowExW failed.\n";
        return 4;
    }

    if (!app.renderer.Initialize(hwnd, error))
    {
        std::wcerr << error << L"\n";
        return 5;
    }

    RenderCurrentFrame();
    auto next_tick = std::chrono::steady_clock::now();
    auto next_title = std::chrono::steady_clock::now();

    MSG msg {};
    while (!app.quit)
    {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        const auto now = std::chrono::steady_clock::now();
        if (app.playing && now >= next_tick)
        {
            const int total = std::max<int>(1, static_cast<int>(app.snapshot.frame_count));
            const int next_frame = WrapFrame(app.current_frame + 1, total);
            RequestFrame(*app.stream.shared, next_frame);
            ReadStableSnapshot(app.stream.shared, app.snapshot, 10);
            if (FindReadySlot(app.snapshot, next_frame) >= 0)
                RenderFrame(next_frame);
            else
            {
                ++app.misses;
                ++app.underruns;
            }
            next_tick += std::chrono::microseconds(1000000 / std::max(1, app.options.fps));
            if (std::chrono::steady_clock::now() > next_tick + std::chrono::milliseconds(250))
                next_tick = std::chrono::steady_clock::now();
        }
        else
        {
            Sleep(0);
        }

        if (now >= next_title)
        {
            UpdateTitle(hwnd);
            next_title = now + std::chrono::milliseconds(250);
        }
    }

    app.renderer.Shutdown();
    if (app.sidecar.process)
        TerminateProcess(app.sidecar.process, 0);
    timeEndPeriod(1);
    return 0;
}
