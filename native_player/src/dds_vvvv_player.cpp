#include "sequence_probe.h"

#include <windows.h>
#include <avrt.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <mmsystem.h>

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
using Clock = std::chrono::steady_clock;

constexpr uint32_t kDxgiFormatBc6hUf16 = 95;

struct Options
{
    std::filesystem::path folder;
    int fps = 60;
    int preload = 2;
    int workers = 4;
    int run_frames = 0;
    bool fullscreen = false;
    bool no_title = false;
};

struct FrameTexture
{
    int frame = -1;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> srv;
};

struct ReadyPayload
{
    int frame = -1;
    std::vector<uint8_t> bytes;
};

struct UploadJob
{
    int frame = -1;
};

struct SharedCache
{
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<UploadJob> jobs;
    std::vector<FrameTexture> ready;
    bool quit = false;
};

struct Stats
{
    int presented = 0;
    int held = 0;
    int misses = 0;
    int sequence_drops = 0;
    int slow_gt_20ms = 0;
    double max_frame_ms = 0.0;
};

struct Renderer
{
    HWND hwnd = nullptr;
    int width = 1280;
    int height = 720;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swapchain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
};

std::atomic<bool> g_quit = false;

struct WindowSize
{
    int width = 1280;
    int height = 720;
};

std::wstring HrString(HRESULT hr)
{
    wchar_t buf[32] {};
    swprintf_s(buf, L"0x%08X", static_cast<unsigned>(hr));
    return buf;
}

uint32_t Bc6RowPitch(int width)
{
    return static_cast<uint32_t>(((width + 3) / 4) * 16);
}

uint32_t Bc6BlockRows(int height)
{
    return static_cast<uint32_t>((height + 3) / 4);
}

int WrapFrame(int frame, int total)
{
    if (total <= 0)
        return 0;
    frame %= total;
    return frame < 0 ? frame + total : frame;
}

bool ParseOptions(int argc, wchar_t** argv, Options& options)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if ((arg == L"--folder" || arg == L"-f") && i + 1 < argc)
            options.folder = argv[++i];
        else if ((arg == L"--fps") && i + 1 < argc)
            options.fps = std::max(1, _wtoi(argv[++i]));
        else if ((arg == L"--preload") && i + 1 < argc)
            options.preload = std::clamp(_wtoi(argv[++i]), 1, 16);
        else if ((arg == L"--workers") && i + 1 < argc)
            options.workers = std::clamp(_wtoi(argv[++i]), 1, 16);
        else if ((arg == L"--run-frames") && i + 1 < argc)
            options.run_frames = std::max(0, _wtoi(argv[++i]));
        else if (arg == L"--fullscreen")
            options.fullscreen = true;
        else if (arg == L"--no-title")
            options.no_title = true;
        else if (arg.size() > 2 && arg[0] == L'-' && arg[1] == L'-')
        {
            std::wcerr << L"unknown option: " << arg << L"\n";
            return false;
        }
        else if (options.folder.empty())
            options.folder = arg;
    }
    if (options.folder.empty())
    {
        std::wcerr << L"Usage: dds_vvvv_player --folder path [--preload 2] [--workers 4] [--fps 60] [--fullscreen] [--run-frames N]\n";
        return false;
    }
    return true;
}

bool ReadDdsPayload(const std::filesystem::path& path, const SequenceFrameInfo& info, std::vector<uint8_t>& payload)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;
    payload.resize(static_cast<size_t>(info.payload_bytes));
    file.seekg(static_cast<std::streamoff>(info.payload_offset), std::ios::beg);
    file.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
    return !!file;
}

bool CompileShader(const char* source, const char* entry, const char* target, ComPtr<ID3DBlob>& blob, std::wstring& error)
{
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(
        source,
        strlen(source),
        nullptr,
        nullptr,
        nullptr,
        entry,
        target,
        flags,
        0,
        &blob,
        &errors);
    if (FAILED(hr))
    {
        error = L"D3DCompile failed " + HrString(hr);
        if (errors)
        {
            const char* msg = static_cast<const char*>(errors->GetBufferPointer());
            std::string narrow(msg, msg + errors->GetBufferSize());
            error += L": " + std::wstring(narrow.begin(), narrow.end());
        }
        return false;
    }
    return true;
}

bool CreateRenderTarget(Renderer& r, std::wstring& error)
{
    ComPtr<ID3D11Texture2D> backbuffer;
    HRESULT hr = r.swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
    if (FAILED(hr))
    {
        error = L"GetBuffer failed " + HrString(hr);
        return false;
    }
    hr = r.device->CreateRenderTargetView(backbuffer.Get(), nullptr, &r.rtv);
    if (FAILED(hr))
    {
        error = L"CreateRenderTargetView failed " + HrString(hr);
        return false;
    }
    return true;
}

bool InitRenderer(Renderer& r, HWND hwnd, int width, int height, std::wstring& error)
{
    r.hwnd = hwnd;
    r.width = width;
    r.height = height;

    UINT device_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL actual_level {};
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        device_flags,
        &feature_level,
        1,
        D3D11_SDK_VERSION,
        &r.device,
        &actual_level,
        &r.context);
    if (FAILED(hr))
    {
        error = L"D3D11CreateDevice failed " + HrString(hr);
        return false;
    }

    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    hr = r.device.As(&dxgi_device);
    if (FAILED(hr) || FAILED(dxgi_device->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
    {
        error = L"DXGI factory query failed";
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc {};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 3;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    hr = factory->CreateSwapChainForHwnd(r.device.Get(), hwnd, &desc, nullptr, nullptr, &r.swapchain);
    if (FAILED(hr))
    {
        error = L"CreateSwapChainForHwnd failed " + HrString(hr);
        return false;
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    if (!CreateRenderTarget(r, error))
        return false;

    static constexpr char kShader[] = R"(
Texture2D<float4> SourceTex : register(t0);
SamplerState LinearSampler : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut VS(uint vertex_id : SV_VertexID)
{
    float2 pos[3] = { float2(-1.0, -1.0), float2(-1.0, 3.0), float2(3.0, -1.0) };
    float2 uv[3] = { float2(0.0, 1.0), float2(0.0, -1.0), float2(2.0, 1.0) };
    VSOut o;
    o.pos = float4(pos[vertex_id], 0.0, 1.0);
    o.uv = uv[vertex_id];
    return o;
}

float4 PS(VSOut input) : SV_Target
{
    float3 c = SourceTex.Sample(LinearSampler, input.uv).rgb;
    return float4(saturate(c), 1.0);
}
)";

    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_blob;
    if (!CompileShader(kShader, "VS", "vs_5_0", vs_blob, error) ||
        !CompileShader(kShader, "PS", "ps_5_0", ps_blob, error))
        return false;
    hr = r.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &r.vs);
    if (FAILED(hr))
    {
        error = L"CreateVertexShader failed " + HrString(hr);
        return false;
    }
    hr = r.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &r.ps);
    if (FAILED(hr))
    {
        error = L"CreatePixelShader failed " + HrString(hr);
        return false;
    }

    D3D11_SAMPLER_DESC sampler_desc {};
    sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
    hr = r.device->CreateSamplerState(&sampler_desc, &r.sampler);
    if (FAILED(hr))
    {
        error = L"CreateSamplerState failed " + HrString(hr);
        return false;
    }

    return true;
}

void Render(Renderer& r, ID3D11ShaderResourceView* srv)
{
    const float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    r.context->OMSetRenderTargets(1, r.rtv.GetAddressOf(), nullptr);
    r.context->ClearRenderTargetView(r.rtv.Get(), clear);
    D3D11_VIEWPORT viewport {};
    viewport.Width = static_cast<float>(r.width);
    viewport.Height = static_cast<float>(r.height);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    r.context->RSSetViewports(1, &viewport);
    r.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    r.context->VSSetShader(r.vs.Get(), nullptr, 0);
    r.context->PSSetShader(r.ps.Get(), nullptr, 0);
    r.context->PSSetShaderResources(0, 1, &srv);
    r.context->PSSetSamplers(0, 1, r.sampler.GetAddressOf());
    r.context->Draw(3, 0);
    ID3D11ShaderResourceView* null_srv = nullptr;
    r.context->PSSetShaderResources(0, 1, &null_srv);
}

bool CreateEmptyBc6Texture(
    ID3D11Device* device,
    const SequenceFrameInfo& info,
    FrameTexture& out)
{
    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = static_cast<UINT>(info.width);
    desc.Height = static_cast<UINT>(info.height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = static_cast<DXGI_FORMAT>(kDxgiFormatBc6hUf16);
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    FrameTexture created;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &created.texture);
    if (FAILED(hr))
        return false;
    hr = device->CreateShaderResourceView(created.texture.Get(), nullptr, &created.srv);
    if (FAILED(hr))
        return false;
    out = std::move(created);
    return true;
}

void UploadPayloadToTexture(
    ID3D11DeviceContext* context,
    const SequenceFrameInfo& info,
    const ReadyPayload& payload,
    FrameTexture& texture)
{
    context->UpdateSubresource(
        texture.texture.Get(),
        0,
        nullptr,
        payload.bytes.data(),
        Bc6RowPitch(info.width),
        static_cast<UINT>(payload.bytes.size()));
    texture.frame = payload.frame;
}

bool CreateTextureFromDds(
    ID3D11Device* device,
    const std::filesystem::path& path,
    const SequenceFrameInfo& info,
    int frame,
    FrameTexture& out)
{
    std::vector<uint8_t> payload;
    if (!ReadDdsPayload(path, info, payload))
        return false;

    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = static_cast<UINT>(info.width);
    desc.Height = static_cast<UINT>(info.height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = static_cast<DXGI_FORMAT>(kDxgiFormatBc6hUf16);
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA subresource {};
    subresource.pSysMem = payload.data();
    subresource.SysMemPitch = Bc6RowPitch(info.width);
    subresource.SysMemSlicePitch = static_cast<UINT>(payload.size());

    FrameTexture created;
    HRESULT hr = device->CreateTexture2D(&desc, &subresource, &created.texture);
    if (FAILED(hr))
        return false;
    hr = device->CreateShaderResourceView(created.texture.Get(), nullptr, &created.srv);
    if (FAILED(hr))
        return false;
    created.frame = frame;
    out = std::move(created);
    return true;
}

FrameTexture* FindReadyTexture(std::vector<FrameTexture>& ready, int frame)
{
    for (auto& item : ready)
    {
        if (item.frame == frame && item.srv)
            return &item;
    }
    return nullptr;
}

ReadyPayload* FindReadyPayload(std::vector<ReadyPayload>& ready, int frame)
{
    for (auto& item : ready)
    {
        if (item.frame == frame && !item.bytes.empty())
            return &item;
    }
    return nullptr;
}

void TrimReadyTextures(std::vector<FrameTexture>& ready, int current, int total, int keep)
{
    auto distance_ahead = [current, total](int frame) {
        return WrapFrame(frame - current, total);
    };
    ready.erase(
        std::remove_if(
            ready.begin(),
            ready.end(),
            [&](const FrameTexture& item) {
                return distance_ahead(item.frame) > keep;
            }),
        ready.end());
}

void TrimReadyPayloads(std::vector<ReadyPayload>& ready, int current, int total, int keep)
{
    auto distance_ahead = [current, total](int frame) {
        return WrapFrame(frame - current, total);
    };
    ready.erase(
        std::remove_if(
            ready.begin(),
            ready.end(),
            [&](const ReadyPayload& item) {
                return distance_ahead(item.frame) > keep;
            }),
        ready.end());
}

void QueueFrame(SharedCache& cache, int frame)
{
    std::lock_guard<std::mutex> lock(cache.mutex);
    for (const auto& job : cache.jobs)
    {
        if (job.frame == frame)
            return;
    }
    for (const auto& ready : cache.ready)
    {
        if (ready.frame == frame)
            return;
    }
    cache.jobs.push_back({ frame });
    cache.cv.notify_one();
}

void LoaderThread(
    ID3D11Device* device,
    const SequenceProbeResult* probe,
    SharedCache* cache,
    int preload)
{
    (void)preload;
    while (true)
    {
        UploadJob job;
        {
            std::unique_lock<std::mutex> lock(cache->mutex);
            cache->cv.wait(lock, [&] { return cache->quit || !cache->jobs.empty(); });
            if (cache->quit)
                return;
            job = cache->jobs.front();
            cache->jobs.pop_front();
        }

        FrameTexture texture;
        const auto& path = probe->files[static_cast<size_t>(job.frame)];
        if (!CreateTextureFromDds(device, path, probe->first_frame, job.frame, texture))
            continue;

        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            if (!FindReadyTexture(cache->ready, job.frame))
                cache->ready.push_back(std::move(texture));
        }
    }
}

int ChooseUploadSlot(std::vector<FrameTexture>& slots, int current, int total)
{
    for (int i = 0; i < static_cast<int>(slots.size()); ++i)
    {
        if (!slots[static_cast<size_t>(i)].srv || slots[static_cast<size_t>(i)].frame < 0)
            return i;
    }

    int best_slot = 0;
    int best_distance = -1;
    for (int i = 0; i < static_cast<int>(slots.size()); ++i)
    {
        const int distance = WrapFrame(slots[static_cast<size_t>(i)].frame - current, total);
        if (distance > best_distance)
        {
            best_distance = distance;
            best_slot = i;
        }
    }
    return best_slot;
}

bool GpuHasFrame(std::vector<FrameTexture>& slots, int frame)
{
    return FindReadyTexture(slots, frame) != nullptr;
}

int CountReadyRun(std::vector<FrameTexture>& ready, int start, int total, int count)
{
    int count_ready = 0;
    for (int i = 0; i < count; ++i)
    {
        if (!FindReadyTexture(ready, WrapFrame(start + i, total)))
            break;
        ++count_ready;
    }
    return count_ready;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_CLOSE || msg == WM_DESTROY)
    {
        g_quit = true;
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_KEYDOWN && wparam == VK_ESCAPE)
    {
        g_quit = true;
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

WindowSize FitToMonitorWorkArea(int source_width, int source_height, bool fullscreen)
{
    const int screen_width = GetSystemMetrics(SM_CXSCREEN);
    const int screen_height = GetSystemMetrics(SM_CYSCREEN);
    if (fullscreen)
        return { screen_width, screen_height };

    RECT work_area {};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0))
        work_area = RECT { 0, 0, screen_width, screen_height };

    const int work_width = static_cast<int>(work_area.right - work_area.left);
    const int work_height = static_cast<int>(work_area.bottom - work_area.top);
    const int max_width = std::max(320, work_width - 80);
    const int max_height = std::max(240, work_height - 120);
    const double scale = std::min({
        1.0,
        static_cast<double>(max_width) / static_cast<double>(std::max(1, source_width)),
        static_cast<double>(max_height) / static_cast<double>(std::max(1, source_height)) });

    return {
        std::max(320, static_cast<int>(std::round(static_cast<double>(source_width) * scale))),
        std::max(240, static_cast<int>(std::round(static_cast<double>(source_height) * scale))) };
}

HWND CreatePlayerWindow(HINSTANCE instance, int width, int height, bool fullscreen, bool no_title)
{
    WNDCLASSW wc {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"DDS_VVVV_PARITY_PLAYER";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    DWORD style = fullscreen ? WS_POPUP : (WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    const WindowSize fitted = FitToMonitorWorkArea(width, height, fullscreen);
    RECT rect { 0, 0, fitted.width, fitted.height };
    AdjustWindowRect(&rect, style, FALSE);
    const int window_width = rect.right - rect.left;
    const int window_height = rect.bottom - rect.top;
    const int x = fullscreen ? 0 : std::max(0, (GetSystemMetrics(SM_CXSCREEN) - window_width) / 2);
    const int y = fullscreen ? 0 : std::max(0, (GetSystemMetrics(SM_CYSCREEN) - window_height) / 2);
    HWND hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        no_title ? L"" : L"DDS VVVV Parity Player",
        style,
        x,
        y,
        window_width,
        window_height,
        nullptr,
        nullptr,
        instance,
        nullptr);
    ShowWindow(hwnd, SW_SHOW);
    return hwnd;
}

bool PumpMessages()
{
    MSG msg {};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT)
            return false;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return !g_quit.load();
}
}

int wmain(int argc, wchar_t** argv)
{
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    DWORD avrt_task_index = 0;
    HANDLE avrt_handle = AvSetMmThreadCharacteristicsW(L"Playback", &avrt_task_index);
    if (avrt_handle)
        AvSetMmThreadPriority(avrt_handle, AVRT_PRIORITY_CRITICAL);

    Options options;
    if (!ParseOptions(argc, argv, options))
        return 1;

    SequenceProbeResult probe;
    std::wstring error;
    if (!ProbeSequenceFolder(options.folder, probe, error))
    {
        std::wcerr << L"probe failed: " << error << L"\n";
        return 2;
    }
    if (!probe.is_dds_bc6u)
    {
        std::wcerr << L"folder is not a BC6U DDS sequence\n";
        return 2;
    }

    const int total_frames = static_cast<int>(probe.files.size());
    const int width = probe.first_frame.display_width > 0 ? probe.first_frame.display_width : probe.first_frame.width;
    const int height = probe.first_frame.display_height > 0 ? probe.first_frame.display_height : probe.first_frame.height;
    std::wcout << L"vvvv parity player frames=" << total_frames
               << L" size=" << width << L"x" << height
               << L" preload=" << options.preload
               << L" workers=" << options.workers
               << L" fps=" << options.fps << L"\n";

    HINSTANCE instance = GetModuleHandleW(nullptr);
    HWND hwnd = CreatePlayerWindow(instance, width, height, options.fullscreen, options.no_title);
    if (!hwnd)
    {
        std::wcerr << L"window creation failed\n";
        return 3;
    }

    Renderer renderer;
    RECT client_rect {};
    GetClientRect(hwnd, &client_rect);
    const int present_width = std::max(1L, client_rect.right - client_rect.left);
    const int present_height = std::max(1L, client_rect.bottom - client_rect.top);
    if (!InitRenderer(renderer, hwnd, present_width, present_height, error))
    {
        std::wcerr << error << L"\n";
        return 4;
    }

    SharedCache cache;
    std::vector<std::thread> loaders;
    loaders.reserve(static_cast<size_t>(options.workers));
    for (int i = 0; i < options.workers; ++i)
        loaders.emplace_back(LoaderThread, renderer.device.Get(), &probe, &cache, options.preload);

    for (int i = 0; i <= options.preload; ++i)
        QueueFrame(cache, WrapFrame(i, total_frames));

    const int warmup_target = options.preload + 1;
    while (PumpMessages())
    {
        int ready_count = 0;
        {
            std::lock_guard<std::mutex> lock(cache.mutex);
            ready_count = CountReadyRun(cache.ready, 0, total_frames, warmup_target);
        }
        if (ready_count >= warmup_target)
            break;
        Sleep(1);
    }
    FrameTexture current_texture;
    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        if (FrameTexture* ready = FindReadyTexture(cache.ready, 0))
            current_texture = *ready;
    }

    Stats stats;
    int current_frame = 0;
    int last_presented_frame = -1;
    LARGE_INTEGER qpf {};
    QueryPerformanceFrequency(&qpf);
    auto last_tick = Clock::now();
    auto playback_started = Clock::now();

    while (PumpMessages())
    {
        const auto frame_started = Clock::now();
        const int next_frame = WrapFrame(current_frame + 1, total_frames);
        for (int i = 0; i <= options.preload; ++i)
            QueueFrame(cache, WrapFrame(current_frame + i, total_frames));

        FrameTexture selected;
        bool advanced = false;
        {
            std::lock_guard<std::mutex> lock(cache.mutex);
            if (FrameTexture* ready = FindReadyTexture(cache.ready, current_frame))
            {
                selected = *ready;
                advanced = true;
            }
            TrimReadyTextures(cache.ready, current_frame, total_frames, options.preload + 4);
        }

        if (!advanced && current_texture.srv)
        {
            selected = current_texture;
            ++stats.held;
            ++stats.misses;
        }
        else
        {
            current_texture = selected;
        }

        if (selected.srv)
        {
            Render(renderer, selected.srv.Get());
            HRESULT hr = renderer.swapchain->Present(1, 0);
            if (FAILED(hr))
            {
                std::wcerr << L"Present failed " << HrString(hr) << L"\n";
                break;
            }
            if (last_presented_frame >= 0 &&
                selected.frame != WrapFrame(last_presented_frame + 1, total_frames))
            {
                ++stats.sequence_drops;
            }
            last_presented_frame = selected.frame;
            ++stats.presented;
        }

        current_frame = next_frame;

        const double frame_ms = std::chrono::duration<double, std::milli>(Clock::now() - frame_started).count();
        stats.max_frame_ms = std::max(stats.max_frame_ms, frame_ms);
        if (frame_ms > 20.0)
            ++stats.slow_gt_20ms;
        const auto now = Clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_tick).count() >= 1)
        {
            last_tick = now;
            if (!options.no_title)
            {
                wchar_t title[256] {};
                swprintf_s(
                    title,
                    L"DDS VVVV Parity frame=%d presented=%d held=%d misses=%d seqdrops=%d slow20=%d maxMs=%.3f",
                    current_frame,
                    stats.presented,
                    stats.held,
                    stats.misses,
                    stats.sequence_drops,
                    stats.slow_gt_20ms,
                    stats.max_frame_ms);
                SetWindowTextW(hwnd, title);
            }
        }

        if (options.run_frames > 0 && stats.presented >= options.run_frames)
            break;
    }

    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        cache.quit = true;
    }
    cache.cv.notify_all();
    for (auto& loader : loaders)
    {
        if (loader.joinable())
            loader.join();
    }

    if (avrt_handle)
        AvRevertMmThreadCharacteristics(avrt_handle);
    timeEndPeriod(1);

    const double playback_seconds =
        std::chrono::duration<double>(Clock::now() - playback_started).count();
    const double measured_fps = playback_seconds > 0.0
        ? static_cast<double>(stats.presented) / playback_seconds
        : 0.0;

    std::wcout << L"summary presented=" << stats.presented
               << L" held=" << stats.held
               << L" misses=" << stats.misses
               << L" seqdrops=" << stats.sequence_drops
               << L" slowGt20=" << stats.slow_gt_20ms
               << L" maxFrameMs=" << stats.max_frame_ms << L"\n";
    std::wcout << L"playbackSeconds=" << playback_seconds
               << L" measuredFps=" << measured_fps << L"\n";
    return 0;
}
