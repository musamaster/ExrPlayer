#include "sequence_probe.h"

#include <windows.h>
#include <avrt.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <dxgi1_4.h>
#include <mmsystem.h>

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <cmath>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef EXR_PLAYER_HAS_OCIO
#define EXR_PLAYER_HAS_OCIO 0
#endif

#if EXR_PLAYER_HAS_OCIO
#include <OpenColorIO/OpenColorIO.h>
#endif

using Microsoft::WRL::ComPtr;

namespace
{
using Clock = std::chrono::steady_clock;

constexpr uint32_t kDxgiFormatBc6hUf16 = 95;
constexpr int kDebugOverlayWidth = 560;
constexpr int kDebugOverlayHeight = 188;

enum class DisplayTransform
{
    Linear,
    OcioAces13Srgb,
};

struct Options
{
    std::filesystem::path folder;
    int fps = 60;
    int preload = 2;
    int workers = 4;
    int run_frames = 0;
    bool fullscreen = false;
    bool no_title = false;
    bool debug_overlay = false;
    DisplayTransform display_transform = DisplayTransform::Linear;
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
    ComPtr<IDXGIAdapter3> adapter3;
    ComPtr<IDXGISwapChain1> swapchain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps_linear;
    ComPtr<ID3D11PixelShader> ps_ocio;
    ComPtr<ID3D11PixelShader> ps_overlay;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11BlendState> overlay_blend;
    ComPtr<ID3D11Texture2D> overlay_texture;
    ComPtr<ID3D11ShaderResourceView> overlay_srv;
};

std::atomic<bool> g_quit = false;
std::atomic<bool> g_debug_overlay_visible = false;
std::atomic<bool> g_use_ocio = false;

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

std::wstring WidenAscii(const std::string& text)
{
    return std::wstring(text.begin(), text.end());
}

bool ParseDisplayTransform(const std::wstring& value, DisplayTransform& transform)
{
    std::wstring lower = value;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(towlower(c));
    });

    if (lower == L"linear" || lower == L"none" || lower == L"off")
    {
        transform = DisplayTransform::Linear;
        return true;
    }
    if (lower == L"ocio13-srgb" || lower == L"ocio-aces13-srgb" ||
        lower == L"aces13-srgb" || lower == L"aces1.3-srgb" ||
        lower == L"aces-1.3-srgb" || lower == L"srgb" ||
        lower == L"rec709" || lower == L"aces13-rec709")
    {
        transform = DisplayTransform::OcioAces13Srgb;
        return true;
    }
    return false;
}

const wchar_t* DisplayTransformName(DisplayTransform transform)
{
    return transform == DisplayTransform::OcioAces13Srgb
        ? L"OCIO ACES13 SRGB"
        : L"LINEAR";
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
        else if (arg == L"--debug-overlay" || arg == L"--debug-window")
            options.debug_overlay = true;
        else if ((arg == L"--display-transform" || arg == L"--view-transform") && i + 1 < argc)
        {
            if (!ParseDisplayTransform(argv[++i], options.display_transform))
            {
                std::wcerr << L"unknown display transform\n";
                return false;
            }
        }
        else if (arg == L"--ocio13-srgb" || arg == L"--aces13-srgb" || arg == L"--ocio")
            options.display_transform = DisplayTransform::OcioAces13Srgb;
        else if (arg == L"--linear")
            options.display_transform = DisplayTransform::Linear;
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
        std::wcerr << L"Usage: dds_vvvv_player --folder path [--preload 2] [--workers 4] [--fps 60] [--display-transform linear|ocio13-srgb] [--debug-overlay] [--fullscreen] [--run-frames N]\n";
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

const char* FullscreenVertexShaderSource()
{
    return R"(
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
)";
}

std::string BuildLinearShaderSource()
{
    std::string shader = R"(
Texture2D<float4> SourceTex : register(t0);
SamplerState LinearSampler : register(s0);
)";
    shader += FullscreenVertexShaderSource();
    shader += R"(
float4 PS(VSOut input) : SV_Target
{
    float3 c = SourceTex.Sample(LinearSampler, input.uv).rgb;
    return float4(saturate(c), 1.0);
}
)";
    return shader;
}

bool BuildOcioAces13SrgbShaderSource(std::string& out_shader, std::wstring& error)
{
#if EXR_PLAYER_HAS_OCIO
    try
    {
        namespace OCIO = OCIO_NAMESPACE;

        const OCIO::ConstConfigRcPtr config =
            OCIO::Config::CreateFromBuiltinConfig("cg-config-v2.2.0_aces-v1.3_ocio-v2.4");
        const OCIO::ConstProcessorRcPtr processor =
            config->getProcessor("ACEScg", "sRGB - Display", "ACES 1.0 - SDR Video", OCIO::TRANSFORM_DIR_FORWARD);
        const OCIO::ConstGPUProcessorRcPtr gpu_processor =
            processor->getOptimizedGPUProcessor(OCIO::OPTIMIZATION_DEFAULT);

        OCIO::GpuShaderDescRcPtr shader_desc = OCIO::GpuShaderDesc::CreateShaderDesc();
        shader_desc->setLanguage(OCIO::GPU_LANGUAGE_HLSL_SM_5_0);
        shader_desc->setFunctionName("OCIOConvert");
        shader_desc->setResourcePrefix("Ocio");
        shader_desc->setAllowTexture1D(false);
        gpu_processor->extractGpuShaderInfo(shader_desc);

        if (shader_desc->getNumTextures() != 0 || shader_desc->getNum3DTextures() != 0)
        {
            std::wstringstream ss;
            ss << L"OCIO generated "
               << shader_desc->getNumTextures() << L" 2D LUT(s) and "
               << shader_desc->getNum3DTextures() << L" 3D LUT(s); LUT resources are not bound in this lightweight DDS player.";
            error = ss.str();
            return false;
        }

        const char* generated_ocio = shader_desc->getShaderText();
        if (!generated_ocio || generated_ocio[0] == '\0')
        {
            error = L"OCIO generated an empty shader.";
            return false;
        }

        out_shader = R"(
Texture2D<float4> SourceTex : register(t0);
SamplerState LinearSampler : register(s0);
)";
        out_shader += FullscreenVertexShaderSource();
        out_shader += "\n";
        out_shader += generated_ocio;
        out_shader += R"(

float4 PS(VSOut input) : SV_Target
{
    float4 sample = SourceTex.Sample(LinearSampler, input.uv);
    float4 display = OCIOConvert(float4(sample.rgb, 1.0));
    return float4(saturate(display.rgb), 1.0);
}
)";
        return true;
    }
    catch (const OCIO_NAMESPACE::Exception& ex)
    {
        error = L"OCIO ACES 1.3 sRGB shader generation failed: " + WidenAscii(ex.what());
        return false;
    }
    catch (const std::exception& ex)
    {
        error = L"OCIO ACES 1.3 sRGB shader generation failed: " + WidenAscii(ex.what());
        return false;
    }
#else
    (void)out_shader;
    error = L"OCIO display transform requested, but this build was not linked with OpenColorIO.";
    return false;
#endif
}

std::string BuildOverlayShaderSource()
{
    std::string shader = R"(
Texture2D<float4> OverlayTex : register(t0);
)";
    shader += FullscreenVertexShaderSource();
    shader += R"(
float4 PSOverlay(VSOut input) : SV_Target
{
    int2 p = int2(input.pos.xy) - int2(12, 12);
    if (p.x < 0 || p.y < 0 || p.x >= )";
    shader += std::to_string(kDebugOverlayWidth);
    shader += R"( || p.y >= )";
    shader += std::to_string(kDebugOverlayHeight);
    shader += R"()
        return float4(0.0, 0.0, 0.0, 0.0);
    return OverlayTex.Load(int3(p, 0));
}
)";
    return shader;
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

bool InitRenderer(Renderer& r, HWND hwnd, int width, int height, bool want_ocio, std::wstring& error)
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
    adapter.As(&r.adapter3);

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

    const std::string linear_shader = BuildLinearShaderSource();
    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_linear_blob;
    if (!CompileShader(linear_shader.c_str(), "VS", "vs_5_0", vs_blob, error) ||
        !CompileShader(linear_shader.c_str(), "PS", "ps_5_0", ps_linear_blob, error))
        return false;
    hr = r.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &r.vs);
    if (FAILED(hr))
    {
        error = L"CreateVertexShader failed " + HrString(hr);
        return false;
    }
    hr = r.device->CreatePixelShader(ps_linear_blob->GetBufferPointer(), ps_linear_blob->GetBufferSize(), nullptr, &r.ps_linear);
    if (FAILED(hr))
    {
        error = L"CreatePixelShader(linear) failed " + HrString(hr);
        return false;
    }

#if EXR_PLAYER_HAS_OCIO
    const bool compile_ocio = true;
#else
    const bool compile_ocio = want_ocio;
#endif

    if (compile_ocio)
    {
        std::string ocio_shader;
        ComPtr<ID3DBlob> ps_ocio_blob;
        if (!BuildOcioAces13SrgbShaderSource(ocio_shader, error) ||
            !CompileShader(ocio_shader.c_str(), "PS", "ps_5_0", ps_ocio_blob, error))
        {
            if (!want_ocio)
                error.clear();
            else
                return false;
        }
        else
        {
            hr = r.device->CreatePixelShader(ps_ocio_blob->GetBufferPointer(), ps_ocio_blob->GetBufferSize(), nullptr, &r.ps_ocio);
            if (FAILED(hr))
            {
                error = L"CreatePixelShader(OCIO) failed " + HrString(hr);
                return false;
            }
        }
        if (want_ocio && !r.ps_ocio)
            return false;
    }

    const std::string overlay_shader = BuildOverlayShaderSource();
    ComPtr<ID3DBlob> ps_overlay_blob;
    if (!CompileShader(overlay_shader.c_str(), "PSOverlay", "ps_5_0", ps_overlay_blob, error))
        return false;
    hr = r.device->CreatePixelShader(ps_overlay_blob->GetBufferPointer(), ps_overlay_blob->GetBufferSize(), nullptr, &r.ps_overlay);
    if (FAILED(hr))
    {
        error = L"CreatePixelShader(overlay) failed " + HrString(hr);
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

    D3D11_BLEND_DESC blend_desc {};
    blend_desc.RenderTarget[0].BlendEnable = TRUE;
    blend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = r.device->CreateBlendState(&blend_desc, &r.overlay_blend);
    if (FAILED(hr))
    {
        error = L"CreateBlendState(overlay) failed " + HrString(hr);
        return false;
    }

    D3D11_TEXTURE2D_DESC overlay_desc {};
    overlay_desc.Width = kDebugOverlayWidth;
    overlay_desc.Height = kDebugOverlayHeight;
    overlay_desc.MipLevels = 1;
    overlay_desc.ArraySize = 1;
    overlay_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    overlay_desc.SampleDesc.Count = 1;
    overlay_desc.Usage = D3D11_USAGE_DYNAMIC;
    overlay_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    overlay_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = r.device->CreateTexture2D(&overlay_desc, nullptr, &r.overlay_texture);
    if (FAILED(hr))
    {
        error = L"CreateTexture2D(debug overlay) failed " + HrString(hr);
        return false;
    }
    hr = r.device->CreateShaderResourceView(r.overlay_texture.Get(), nullptr, &r.overlay_srv);
    if (FAILED(hr))
    {
        error = L"CreateShaderResourceView(debug overlay) failed " + HrString(hr);
        return false;
    }

    return true;
}

struct VideoMemoryStats
{
    bool valid = false;
    uint64_t usage_mib = 0;
    uint64_t budget_mib = 0;
};

VideoMemoryStats QueryVideoMemory(const Renderer& r)
{
    VideoMemoryStats stats;
    if (!r.adapter3)
        return stats;

    DXGI_QUERY_VIDEO_MEMORY_INFO info {};
    if (SUCCEEDED(r.adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
    {
        stats.valid = true;
        stats.usage_mib = info.CurrentUsage / (1024ull * 1024ull);
        stats.budget_mib = info.Budget / (1024ull * 1024ull);
    }
    return stats;
}

bool UpdateDebugOverlayTexture(Renderer& r, const std::wstring& text)
{
    if (!r.overlay_texture)
        return false;

    BITMAPINFO bmi {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kDebugOverlayWidth;
    bmi.bmiHeader.biHeight = -kDebugOverlayHeight;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc)
        return false;
    HBITMAP bitmap = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits)
    {
        if (bitmap)
            DeleteObject(bitmap);
        DeleteDC(dc);
        return false;
    }

    HGDIOBJ old_bitmap = SelectObject(dc, bitmap);
    HBRUSH panel_brush = CreateSolidBrush(RGB(8, 10, 12));
    HBRUSH border_brush = CreateSolidBrush(RGB(80, 104, 120));
    RECT panel { 0, 0, kDebugOverlayWidth, kDebugOverlayHeight };
    FillRect(dc, &panel, panel_brush);
    FrameRect(dc, &panel, border_brush);

    HFONT font = CreateFontW(
        -16,
        0,
        0,
        0,
        FW_SEMIBOLD,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_OUTLINE_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        FIXED_PITCH | FF_MODERN,
        L"Consolas");
    HGDIOBJ old_font = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);

    RECT title_rect { 16, 10, kDebugOverlayWidth - 16, 34 };
    SetTextColor(dc, RGB(118, 220, 255));
    DrawTextW(dc, L"DDS DEBUG", -1, &title_rect, DT_LEFT | DT_TOP | DT_SINGLELINE);

    RECT text_rect { 16, 40, kDebugOverlayWidth - 16, kDebugOverlayHeight - 12 };
    SetTextColor(dc, RGB(235, 244, 249));
    DrawTextW(dc, text.c_str(), -1, &text_rect, DT_LEFT | DT_TOP | DT_NOCLIP);

    uint8_t* pixel_bytes = static_cast<uint8_t*>(bits);
    for (int i = 0; i < kDebugOverlayWidth * kDebugOverlayHeight; ++i)
        pixel_bytes[static_cast<size_t>(i) * 4u + 3u] = 226u;

    D3D11_MAPPED_SUBRESOURCE mapped {};
    HRESULT hr = r.context->Map(r.overlay_texture.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (SUCCEEDED(hr))
    {
        const uint8_t* src = static_cast<const uint8_t*>(bits);
        for (int y = 0; y < kDebugOverlayHeight; ++y)
        {
            memcpy(
                static_cast<uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                src + static_cast<size_t>(y) * kDebugOverlayWidth * 4u,
                static_cast<size_t>(kDebugOverlayWidth) * 4u);
        }
        r.context->Unmap(r.overlay_texture.Get(), 0);
    }

    SelectObject(dc, old_font);
    SelectObject(dc, old_bitmap);
    DeleteObject(font);
    DeleteObject(panel_brush);
    DeleteObject(border_brush);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return SUCCEEDED(hr);
}

void Render(Renderer& r, ID3D11ShaderResourceView* srv, bool use_ocio)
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
    ID3D11PixelShader* ps = (use_ocio && r.ps_ocio) ? r.ps_ocio.Get() : r.ps_linear.Get();
    r.context->PSSetShader(ps, nullptr, 0);
    r.context->PSSetShaderResources(0, 1, &srv);
    r.context->PSSetSamplers(0, 1, r.sampler.GetAddressOf());
    r.context->Draw(3, 0);
    ID3D11ShaderResourceView* null_srv = nullptr;
    r.context->PSSetShaderResources(0, 1, &null_srv);
}

void DrawDebugOverlay(Renderer& r)
{
    if (!r.overlay_srv || !r.ps_overlay || !r.overlay_blend)
        return;

    const float blend_factor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    r.context->OMSetBlendState(r.overlay_blend.Get(), blend_factor, 0xffffffffu);
    r.context->VSSetShader(r.vs.Get(), nullptr, 0);
    r.context->PSSetShader(r.ps_overlay.Get(), nullptr, 0);
    ID3D11ShaderResourceView* overlay_srv = r.overlay_srv.Get();
    r.context->PSSetShaderResources(0, 1, &overlay_srv);
    r.context->Draw(3, 0);
    ID3D11ShaderResourceView* null_srv = nullptr;
    r.context->PSSetShaderResources(0, 1, &null_srv);
    r.context->OMSetBlendState(nullptr, blend_factor, 0xffffffffu);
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
    if (msg == WM_KEYDOWN && (wparam == 'D'))
    {
        g_debug_overlay_visible = !g_debug_overlay_visible.load();
        return 0;
    }
    if (msg == WM_KEYDOWN && (wparam == 'O' || wparam == 'C'))
    {
        g_use_ocio = !g_use_ocio.load();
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
    g_debug_overlay_visible = options.debug_overlay;
    g_use_ocio = options.display_transform == DisplayTransform::OcioAces13Srgb;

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
               << L" fps=" << options.fps
               << L" view=" << DisplayTransformName(options.display_transform)
               << L" debug=" << (options.debug_overlay ? L"on" : L"off") << L"\n";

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
    if (!InitRenderer(
            renderer,
            hwnd,
            present_width,
            present_height,
            options.display_transform == DisplayTransform::OcioAces13Srgb,
            error))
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
    auto fps_tick = Clock::now();
    auto next_overlay_update = Clock::now();
    auto playback_started = Clock::now();
    int fps_frames = 0;
    double displayed_fps = 0.0;

    while (PumpMessages())
    {
        const auto frame_started = Clock::now();
        const int next_frame = WrapFrame(current_frame + 1, total_frames);
        for (int i = 0; i <= options.preload; ++i)
            QueueFrame(cache, WrapFrame(current_frame + i, total_frames));

        FrameTexture selected;
        bool advanced = false;
        int ready_total = 0;
        int ready_run = 0;
        int queued_jobs = 0;
        {
            std::lock_guard<std::mutex> lock(cache.mutex);
            if (FrameTexture* ready = FindReadyTexture(cache.ready, current_frame))
            {
                selected = *ready;
                advanced = true;
            }
            TrimReadyTextures(cache.ready, current_frame, total_frames, options.preload + 4);
            ready_total = static_cast<int>(cache.ready.size());
            queued_jobs = static_cast<int>(cache.jobs.size());
            ready_run = CountReadyRun(cache.ready, current_frame, total_frames, options.preload + 1);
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
            const auto now_for_overlay = Clock::now();
            if (g_debug_overlay_visible.load() && now_for_overlay >= next_overlay_update)
            {
                const VideoMemoryStats vram = QueryVideoMemory(renderer);
                std::wstringstream debug;
                debug << std::fixed << std::setprecision(1)
                      << L"FRAME   " << selected.frame << L" / " << total_frames << L"\n"
                      << L"FPS     " << displayed_fps << L"   VDROPS " << stats.slow_gt_20ms << L"\n"
                      << L"SEQDROP " << stats.sequence_drops << L"   HELD " << stats.held << L"   MISS " << stats.misses << L"\n"
                      << L"CACHE   RUN " << ready_run << L" / " << (options.preload + 1)
                      << L"   READY " << ready_total << L"   Q " << queued_jobs << L"\n";
                if (vram.valid)
                    debug << L"VRAM    " << vram.usage_mib << L" / " << vram.budget_mib << L" MIB\n";
                else
                    debug << L"VRAM    unavailable\n";
                debug << L"VIEW    "
                      << ((g_use_ocio.load() && renderer.ps_ocio) ? L"OCIO ACES13 SRGB" : L"LINEAR")
                      << L"\nKEYS    D DEBUG   O/C VIEW   ESC QUIT";
                UpdateDebugOverlayTexture(renderer, debug.str());
                next_overlay_update = now_for_overlay + std::chrono::milliseconds(250);
            }

            Render(renderer, selected.srv.Get(), g_use_ocio.load());
            if (g_debug_overlay_visible.load())
                DrawDebugOverlay(renderer);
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
            ++fps_frames;
        }

        current_frame = next_frame;

        const double frame_ms = std::chrono::duration<double, std::milli>(Clock::now() - frame_started).count();
        stats.max_frame_ms = std::max(stats.max_frame_ms, frame_ms);
        if (frame_ms > 20.0)
            ++stats.slow_gt_20ms;
        const auto now = Clock::now();
        const double fps_window_seconds = std::chrono::duration<double>(now - fps_tick).count();
        if (fps_window_seconds >= 0.5)
        {
            displayed_fps = static_cast<double>(fps_frames) / fps_window_seconds;
            fps_frames = 0;
            fps_tick = now;
        }
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_tick).count() >= 1)
        {
            last_tick = now;
            if (!options.no_title)
            {
                wchar_t title[256] {};
                swprintf_s(
                    title,
                    L"DDS VVVV Parity frame=%d fps=%.1f presented=%d held=%d misses=%d seqdrops=%d slow20=%d maxMs=%.3f view=%s",
                    current_frame,
                    displayed_fps,
                    stats.presented,
                    stats.held,
                    stats.misses,
                    stats.sequence_drops,
                    stats.slow_gt_20ms,
                    stats.max_frame_ms,
                    (g_use_ocio.load() && renderer.ps_ocio) ? L"OCIO" : L"Linear");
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
