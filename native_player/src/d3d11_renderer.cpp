#include "d3d11_renderer.h"
#include "cuda_dwab_decoder.h"
#include "cuda_tonemap.h"
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace
{
constexpr double kResidentVramBudgetFraction = 0.68;
constexpr double kTextureAllocationSafetyFactor = 1.12;
constexpr size_t kMinFrameCapacity = 48;
constexpr size_t kMaxFrameCapacity = 168;

std::wstring Widen(const char* text)
{
    if (!text) return L"";
    return std::wstring(text, text + std::strlen(text));
}

struct QuadConstants
{
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    uint32_t display_transform = 1;
    float pad1 = 0.0f;
};

constexpr const char* kVertexShader = R"(
cbuffer QuadConstants : register(b0)
{
    float2 scale;
    uint display_transform;
    float padding;
};

struct VSOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut main(uint vertex_id : SV_VertexID)
{
    float2 positions[4] =
    {
        float2(-1.0,  1.0),
        float2( 1.0,  1.0),
        float2(-1.0, -1.0),
        float2( 1.0, -1.0)
    };

    float2 uvs[4] =
    {
        float2(0.0, 0.0),
        float2(1.0, 0.0),
        float2(0.0, 1.0),
        float2(1.0, 1.0)
    };

    VSOut outv;
    float2 p = positions[vertex_id];
    outv.position = float4(p.x * scale.x, p.y * scale.y, 0.0, 1.0);
    outv.uv = uvs[vertex_id];
    return outv;
}
)";

constexpr const char* kPixelShader = R"(
Texture2D frame_tex : register(t0);
SamplerState frame_sampler : register(s0);

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return frame_tex.Sample(frame_sampler, uv);
}
)";

constexpr const char* kAces13PixelShader = R"(
Texture2D frame_tex : register(t0);
SamplerState frame_sampler : register(s0);

float3 AcesCgToLinearSrgb(float3 acescg)
{
    return float3(
        dot(float3( 1.70505, -0.62179, -0.08326), acescg),
        dot(float3(-0.13026,  1.14080, -0.01055), acescg),
        dot(float3(-0.02400, -0.12897,  1.15297), acescg));
}

float3 LinearToDisplaySrgb(float3 linear_rgb)
{
    // Temporary realtime display encode. A LUT-backed OCIO path can replace this
    // later; for now this avoids pow() in the hot presentation shader.
    return sqrt(saturate(linear_rgb));
}

float3 AcesFitted(float3 color)
{
    // Lightweight ACES RRT+ODT fit suitable for realtime viewport preview.
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;
    return saturate((color * (a * color + b)) / (color * (c * color + d) + e));
}

float3 Aces20Preview(float3 color)
{
    // Temporary ACES 2.0-ish preview curve: softer shoulder than the ACES 1.x fit.
    color = max(color, float3(0.0, 0.0, 0.0));
    float3 compressed = color / (color + 0.72);
    return saturate(pow(compressed, 1.0 / 1.12));
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 sample = frame_tex.Sample(frame_sampler, uv);
    float3 linear_srgb = AcesCgToLinearSrgb(sample.rgb);
    float3 display_rgb = AcesFitted(linear_srgb);

    return float4(LinearToDisplaySrgb(display_rgb), sample.a);
}
)";

constexpr const char* kAces20PixelShader = R"(
Texture2D frame_tex : register(t0);
SamplerState frame_sampler : register(s0);

float3 AcesCgToLinearSrgb(float3 acescg)
{
    return float3(
        dot(float3( 1.70505, -0.62179, -0.08326), acescg),
        dot(float3(-0.13026,  1.14080, -0.01055), acescg),
        dot(float3(-0.02400, -0.12897,  1.15297), acescg));
}

float3 LinearToDisplaySrgb(float3 linear_rgb)
{
    return sqrt(saturate(linear_rgb));
}

float3 Aces20Preview(float3 color)
{
    color = max(color, float3(0.0, 0.0, 0.0));
    float3 compressed = color / (color + 0.72);
    return saturate(pow(compressed, 1.0 / 1.12));
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 sample = frame_tex.Sample(frame_sampler, uv);
    float3 linear_srgb = AcesCgToLinearSrgb(sample.rgb);
    float3 display_rgb = Aces20Preview(linear_srgb);
    return float4(LinearToDisplaySrgb(display_rgb), sample.a);
}
)";
}

bool D3D11Renderer::Initialize(HWND hwnd, std::wstring& error)
{
    hwnd_ = hwnd;
    slots_.assign(128, {});
    frame_to_slot_.clear();

    if (!CreateDeviceAndSwapChain(hwnd, error)) return false;
    if (!CreatePipeline(error)) return false;
#if defined(EXR_PLAYER_HAS_CUDA)
    {
        std::wstring cuda_error;
        cuda_interop_available_ = CudaInitializeD3D11Interop(device_.Get(), cuda_error);
        cuda_interop_checked_ = true;
    }
#endif
    RECT rc {};
    GetClientRect(hwnd_, &rc);
    Resize(static_cast<uint32_t>(std::max(1L, rc.right - rc.left)),
           static_cast<uint32_t>(std::max(1L, rc.bottom - rc.top)));
    return true;
}

void D3D11Renderer::Shutdown()
{
    std::scoped_lock lock(cache_mutex_, render_mutex_);
#if defined(EXR_PLAYER_HAS_CUDA)
    CudaShutdownD3D11Interop();
#endif
    slots_.clear();
    frame_to_slot_.clear();
    rtv_.Reset();
    constant_buffer_.Reset();
    sampler_.Reset();
    pixel_shader_.Reset();
    aces13_pixel_shader_.Reset();
    aces20_pixel_shader_.Reset();
    vertex_shader_.Reset();
    if (context_)
        context_->ClearState();
    swap_chain_.Reset();
    context_.Reset();
    device_.Reset();
    cuda_interop_checked_ = false;
    cuda_interop_available_ = false;
    hwnd_ = nullptr;
}

void D3D11Renderer::ConfigureFrameCapacity(int frame_width, int frame_height, size_t total_frames, size_t capacity_hint)
{
    std::scoped_lock lock(cache_mutex_, render_mutex_);
    size_t desired = EstimateFrameCapacity(frame_width, frame_height, total_frames);
    if (capacity_hint > 0)
        desired = std::min(desired, capacity_hint);
    const bool same_slot_count = desired != 0 && desired == slots_.size();
    const bool same_frame_count = frame_to_slot_.size() == total_frames;
    if (same_slot_count && same_frame_count)
        return;
    slots_.assign(std::max<size_t>(desired, 1), {});
    frame_to_slot_.assign(total_frames, -1);
}

size_t D3D11Renderer::FrameCapacity() const
{
    std::shared_lock lock(cache_mutex_);
    return slots_.size();
}

bool D3D11Renderer::IsSlotReady(size_t slot_index) const
{
    std::shared_lock lock(cache_mutex_);
    return slot_index < slots_.size() && slots_[slot_index].srv;
}

size_t D3D11Renderer::ResidentFrameCount() const
{
    std::shared_lock lock(cache_mutex_);
    size_t count = 0;
    for (const auto& slot : slots_)
    {
        if (slot.frame_index != static_cast<size_t>(-1) && slot.srv)
            ++count;
    }
    return count;
}

void D3D11Renderer::Resize(uint32_t width, uint32_t height)
{
    std::scoped_lock lock(render_mutex_);
    if (!swap_chain_) return;
    width = std::max<uint32_t>(width, 1u);
    height = std::max<uint32_t>(height, 1u);
    if (width == backbuffer_width_ && height == backbuffer_height_ && rtv_) return;

    backbuffer_width_ = width;
    backbuffer_height_ = height;
    rtv_.Reset();
    swap_chain_->ResizeBuffers(0, backbuffer_width_, backbuffer_height_, DXGI_FORMAT_UNKNOWN, 0);
    CreateRenderTarget();
}

bool D3D11Renderer::HasFrame(size_t frame_index) const
{
    std::shared_lock lock(cache_mutex_);
    return FindSlotIndex(frame_index) >= 0;
}

bool D3D11Renderer::TouchFrame(size_t frame_index)
{
    std::unique_lock lock(cache_mutex_);
    const int slot_index = FindSlotIndex(frame_index);
    if (slot_index < 0)
        return false;
    slots_[static_cast<size_t>(slot_index)].last_used = ++use_counter_;
    return true;
}

bool D3D11Renderer::UploadToSlot(size_t slot_index, size_t frame_index, const DecodedFrame& frame, std::wstring& error)
{
    return UploadToSlotInternal(slot_index, frame_index, frame, true, error);
}

bool D3D11Renderer::TryUploadToSlot(size_t slot_index, size_t frame_index, const DecodedFrame& frame, std::wstring& error)
{
    return UploadToSlotInternal(slot_index, frame_index, frame, false, error);
}

bool D3D11Renderer::EnsureSlotTexture(TextureSlot& slot, int width, int height, std::wstring& error)
{
    if (slot.texture && slot.width == width && slot.height == height)
        return true;

    slot.texture.Reset();
    slot.srv.Reset();

    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, slot.texture.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreateTexture2D failed.";
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc {};
    srv_desc.Format = desc.Format;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels = 1;
    hr = device_->CreateShaderResourceView(slot.texture.Get(), &srv_desc, slot.srv.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreateShaderResourceView failed.";
        slot.texture.Reset();
        return false;
    }
    slot.width = width;
    slot.height = height;
    return true;
}

bool D3D11Renderer::UploadToSlotInternal(size_t slot_index, size_t frame_index, const DecodedFrame& frame, bool wait_for_render, std::wstring& error)
{
    error.clear();
    std::unique_lock render_lock(render_mutex_, std::defer_lock);
    if (wait_for_render)
    {
        render_lock.lock();
    }
    else if (!render_lock.try_lock())
    {
        error = L"Render thread is busy.";
        return false;
    }

    if (!device_ || !context_)
    {
        error = L"D3D11 device is not initialized.";
        return false;
    }

    if (slot_index >= slots_.size())
    {
        error = L"Slot index out of range.";
        return false;
    }

    TextureSlot& slot = slots_[slot_index];
    if (!EnsureSlotTexture(slot, frame.width, frame.height, error))
        return false;

    if (frame.rgba_half.empty())
    {
        if (error.empty())
            error = L"Frame does not contain uploadable pixel data.";
        return false;
    }

    context_->UpdateSubresource(
        slot.texture.Get(),
        0,
        nullptr,
        frame.rgba_half.data(),
        static_cast<UINT>(frame.width * 8),
        0);

    {
        std::unique_lock cache_lock(cache_mutex_);
        slot.frame_index = frame_index;
        slot.last_used = ++use_counter_;
        slot.width = frame.width;
        slot.height = frame.height;
        if (frame_index < frame_to_slot_.size())
            frame_to_slot_[frame_index] = static_cast<int>(slot_index);
    }
    return true;
}

bool D3D11Renderer::UploadPreparedCudaToSlot(
    size_t slot_index,
    size_t frame_index,
    const CudaDwabPreparedFrame& frame,
    std::wstring& error,
    const std::function<void()>& before_copy)
{
    error.clear();
    if (!device_)
    {
        error = L"D3D11 device is not initialized.";
        return false;
    }

#if defined(EXR_PLAYER_HAS_CUDA)
    if (!cuda_interop_checked_ || !cuda_interop_available_)
    {
        std::wstring cuda_error;
        cuda_interop_available_ = CudaInitializeD3D11Interop(device_.Get(), cuda_error);
        cuda_interop_checked_ = true;
        if (!cuda_interop_available_)
        {
            error = cuda_error.empty() ? L"CUDA/D3D11 interop is unavailable." : cuda_error;
            return false;
        }
    }
#endif

    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    {
        std::unique_lock cache_lock(cache_mutex_);
        if (slot_index >= slots_.size())
        {
            error = L"Slot index out of range.";
            return false;
        }
        TextureSlot& slot = slots_[slot_index];
        if (!EnsureSlotTexture(slot, frame.width, frame.height, error))
            return false;
        texture = slot.texture;
    }

    const void* device_rgba_half = nullptr;
    int device_width = 0;
    int device_height = 0;
    if (!ReconstructPreparedDwabFrameCudaDevice(frame, device_rgba_half, device_width, device_height, error))
        return false;

    if (before_copy)
        before_copy();

    {
        std::scoped_lock render_lock(render_mutex_);
        if (!CudaCopyRGBAHalfDeviceToD3D11Texture(device_rgba_half, device_width, device_height, texture.Get(), error))
            return false;
    }

    {
        std::unique_lock cache_lock(cache_mutex_);
        if (slot_index >= slots_.size())
        {
            error = L"Slot index out of range after upload.";
            return false;
        }
        TextureSlot& slot = slots_[slot_index];
        slot.frame_index = frame_index;
        slot.last_used = ++use_counter_;
        slot.width = frame.width;
        slot.height = frame.height;
        if (frame_index < frame_to_slot_.size())
            frame_to_slot_[frame_index] = static_cast<int>(slot_index);
    }
    return true;
}

bool D3D11Renderer::UploadFrame(size_t frame_index, const DecodedFrame& frame, std::wstring& error)
{
    int slot_index = -1;
    {
        std::unique_lock cache_lock(cache_mutex_);
        const int existing = FindSlotIndex(frame_index);
        slot_index = (existing >= 0) ? existing : AcquireSlotIndex(frame.width, frame.height);
    }
    return UploadToSlot(static_cast<size_t>(slot_index), frame_index, frame, error);
}

void D3D11Renderer::RenderSlot(size_t slot_index)
{
    const auto started = std::chrono::high_resolution_clock::now();
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> frame_srv;
    int texture_width = 0;
    int texture_height = 0;
    {
        std::unique_lock cache_lock(cache_mutex_);
        if (slot_index < slots_.size())
        {
            auto& slot = slots_[slot_index];
            slot.last_used = ++use_counter_;
            frame_srv = slot.srv;
            texture_width = slot.width;
            texture_height = slot.height;
        }
    }

    std::scoped_lock render_lock(render_mutex_);
    if (!context_ || !swap_chain_ || !rtv_) return;

    const std::array<float, 4> clear_color { 0.02f, 0.02f, 0.025f, 1.0f };
    context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
    context_->ClearRenderTargetView(rtv_.Get(), clear_color.data());

    D3D11_VIEWPORT viewport {};
    viewport.TopLeftX = 0.0f;
    viewport.TopLeftY = 0.0f;
    viewport.Width = static_cast<float>(backbuffer_width_);
    viewport.Height = static_cast<float>(backbuffer_height_);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &viewport);

    if (frame_srv)
    {
        UpdateAspectConstants(texture_width, texture_height);
        ID3D11ShaderResourceView* srv = frame_srv.Get();
        ID3D11PixelShader* pixel_shader = pixel_shader_.Get();
        if (display_transform_ == DisplayTransform::Aces13Srgb)
            pixel_shader = aces13_pixel_shader_.Get();
        else if (display_transform_ == DisplayTransform::Aces20Srgb)
            pixel_shader = aces20_pixel_shader_.Get();

        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
        context_->PSSetShader(pixel_shader, nullptr, 0);
        context_->VSSetConstantBuffers(0, 1, constant_buffer_.GetAddressOf());
        context_->PSSetShaderResources(0, 1, &srv);
        context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
        context_->Draw(4, 0);

        ID3D11ShaderResourceView* null_srv = nullptr;
        context_->PSSetShaderResources(0, 1, &null_srv);
    }

    swap_chain_->Present(0, 0);

    const auto ended = std::chrono::high_resolution_clock::now();
    const double render_ms = std::chrono::duration<double, std::milli>(ended - started).count();
    render_stats_.last_render_ms = render_ms;
    render_stats_.max_render_ms = std::max(render_stats_.max_render_ms, render_ms);
    render_stats_.avg_render_ms =
        ((render_stats_.avg_render_ms * static_cast<double>(render_stats_.render_count)) + render_ms) /
        static_cast<double>(render_stats_.render_count + 1);
    ++render_stats_.render_count;
}

void D3D11Renderer::Render(size_t frame_index)
{
    int slot_index = -1;
    {
        std::shared_lock cache_lock(cache_mutex_);
        slot_index = FindSlotIndex(frame_index);
    }
    if (slot_index >= 0)
        RenderSlot(static_cast<size_t>(slot_index));
}

D3D11Renderer::RenderStats D3D11Renderer::GetRenderStats() const
{
    std::scoped_lock lock(render_mutex_);
    return render_stats_;
}

void D3D11Renderer::SetDisplayTransform(DisplayTransform transform)
{
    std::scoped_lock lock(render_mutex_);
    display_transform_ = transform;
}

D3D11Renderer::DisplayTransform D3D11Renderer::GetDisplayTransform() const
{
    std::scoped_lock lock(render_mutex_);
    return display_transform_;
}

const wchar_t* D3D11Renderer::DisplayTransformName(DisplayTransform transform)
{
    switch (transform)
    {
    case DisplayTransform::Linear:
        return L"Linear";
    case DisplayTransform::Aces13Srgb:
        return L"ACES 1.3 sRGB";
    case DisplayTransform::Aces20Srgb:
        return L"ACES 2.0 temp sRGB";
    default:
        return L"Unknown";
    }
}

bool D3D11Renderer::CreateDeviceAndSwapChain(HWND hwnd, std::wstring& error)
{
    UINT flags = 0;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    const D3D_FEATURE_LEVEL levels[] =
    {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };

    DXGI_SWAP_CHAIN_DESC swap_desc {};
    swap_desc.BufferCount = 3;
    swap_desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap_desc.OutputWindow = hwnd;
    swap_desc.SampleDesc.Count = 1;
    swap_desc.Windowed = TRUE;
    swap_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &swap_desc,
        swap_chain_.ReleaseAndGetAddressOf(),
        device_.ReleaseAndGetAddressOf(),
        &chosen,
        context_.ReleaseAndGetAddressOf());

    if (FAILED(hr))
    {
        error = L"D3D11CreateDeviceAndSwapChain failed.";
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(context_.As(&multithread)))
        multithread->SetMultithreadProtected(TRUE);

    Microsoft::WRL::ComPtr<IDXGIDevice1> dxgi_device1;
    if (SUCCEEDED(device_.As(&dxgi_device1)))
        dxgi_device1->SetMaximumFrameLatency(1);

    CreateRenderTarget();
    return true;
}

bool D3D11Renderer::CreatePipeline(std::wstring& error)
{
    Microsoft::WRL::ComPtr<ID3DBlob> vs_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> ps_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> aces13_ps_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> aces20_ps_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> err_blob;

    HRESULT hr = D3DCompile(
        kVertexShader,
        std::strlen(kVertexShader),
        nullptr,
        nullptr,
        nullptr,
        "main",
        "vs_5_0",
        0,
        0,
        vs_blob.GetAddressOf(),
        err_blob.GetAddressOf());
    if (FAILED(hr))
    {
        error = L"Vertex shader compile failed: " + Widen(err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
        return false;
    }

    err_blob.Reset();
    hr = D3DCompile(
        kPixelShader,
        std::strlen(kPixelShader),
        nullptr,
        nullptr,
        nullptr,
        "main",
        "ps_5_0",
        0,
        0,
        ps_blob.GetAddressOf(),
        err_blob.GetAddressOf());
    if (FAILED(hr))
    {
        error = L"Pixel shader compile failed: " + Widen(err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
        return false;
    }

    err_blob.Reset();
    hr = D3DCompile(
        kAces13PixelShader,
        std::strlen(kAces13PixelShader),
        nullptr,
        nullptr,
        nullptr,
        "main",
        "ps_5_0",
        0,
        0,
        aces13_ps_blob.GetAddressOf(),
        err_blob.GetAddressOf());
    if (FAILED(hr))
    {
        error = L"ACES 1.3 pixel shader compile failed: " + Widen(err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
        return false;
    }

    err_blob.Reset();
    hr = D3DCompile(
        kAces20PixelShader,
        std::strlen(kAces20PixelShader),
        nullptr,
        nullptr,
        nullptr,
        "main",
        "ps_5_0",
        0,
        0,
        aces20_ps_blob.GetAddressOf(),
        err_blob.GetAddressOf());
    if (FAILED(hr))
    {
        error = L"ACES 2.0 pixel shader compile failed: " + Widen(err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
        return false;
    }

    hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, vertex_shader_.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreateVertexShader failed.";
        return false;
    }

    hr = device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, pixel_shader_.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreatePixelShader failed.";
        return false;
    }

    hr = device_->CreatePixelShader(aces13_ps_blob->GetBufferPointer(), aces13_ps_blob->GetBufferSize(), nullptr, aces13_pixel_shader_.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreatePixelShader failed for ACES 1.3.";
        return false;
    }

    hr = device_->CreatePixelShader(aces20_ps_blob->GetBufferPointer(), aces20_ps_blob->GetBufferSize(), nullptr, aces20_pixel_shader_.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreatePixelShader failed for ACES 2.0.";
        return false;
    }

    D3D11_BUFFER_DESC cb_desc {};
    cb_desc.ByteWidth = sizeof(QuadConstants);
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&cb_desc, nullptr, constant_buffer_.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreateBuffer failed for quad constants.";
        return false;
    }

    D3D11_SAMPLER_DESC sampler_desc {};
    sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device_->CreateSamplerState(&sampler_desc, sampler_.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreateSamplerState failed.";
        return false;
    }

    return true;
}

void D3D11Renderer::CreateRenderTarget()
{
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backbuffer;
    if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(backbuffer.GetAddressOf()))))
        return;
    device_->CreateRenderTargetView(backbuffer.Get(), nullptr, rtv_.ReleaseAndGetAddressOf());
}

size_t D3D11Renderer::EstimateFrameCapacity(int frame_width, int frame_height, size_t total_frames) const
{
    if (!device_ || frame_width <= 0 || frame_height <= 0)
        return std::min<size_t>(kMaxFrameCapacity, std::max<size_t>(kMinFrameCapacity, total_frames));

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc {};
    if (FAILED(device_.As(&dxgi_device)) || FAILED(dxgi_device->GetAdapter(adapter.GetAddressOf())) || FAILED(adapter->GetDesc(&desc)))
        return std::min<size_t>(kMaxFrameCapacity, std::max<size_t>(kMinFrameCapacity, total_frames));

    const size_t bytes_per_frame =
        static_cast<size_t>(frame_width) * static_cast<size_t>(frame_height) * 8u;
    if (bytes_per_frame == 0)
        return std::min<size_t>(kMaxFrameCapacity, std::max<size_t>(kMinFrameCapacity, total_frames));

    uint64_t budget_bytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
    uint64_t current_usage_bytes = 0;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
    if (SUCCEEDED(adapter.As(&adapter3)))
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO info {};
        if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        {
            budget_bytes = info.Budget > 0 ? info.Budget : budget_bytes;
            current_usage_bytes = info.CurrentUsage;
        }
    }

    const double guarded_budget = static_cast<double>(budget_bytes) * kResidentVramBudgetFraction;
    const double live_usage = static_cast<double>(std::min(current_usage_bytes, budget_bytes));
    const double available_bytes = std::max(0.0, guarded_budget - live_usage);
    const double guarded_frame_bytes = static_cast<double>(bytes_per_frame) * kTextureAllocationSafetyFactor;
    const size_t vram_frames = guarded_frame_bytes > 0.0
        ? static_cast<size_t>(available_bytes / guarded_frame_bytes)
        : kMinFrameCapacity;
    const size_t bounded = std::clamp<size_t>(vram_frames, kMinFrameCapacity, kMaxFrameCapacity);
    return std::min(total_frames, bounded);
}

void D3D11Renderer::UpdateAspectConstants(int texture_width, int texture_height)
{
    if (texture_width <= 0 || texture_height <= 0)
        return;
    const float target_aspect = static_cast<float>(backbuffer_width_) / static_cast<float>(std::max(backbuffer_height_, 1u));
    const float image_aspect = static_cast<float>(texture_width) / static_cast<float>(std::max(texture_height, 1));

    QuadConstants constants {};
    constants.display_transform = static_cast<uint32_t>(display_transform_);
    if (image_aspect > target_aspect)
    {
        constants.scale_x = 1.0f;
        constants.scale_y = target_aspect / image_aspect;
    }
    else
    {
        constants.scale_x = image_aspect / target_aspect;
        constants.scale_y = 1.0f;
    }

    D3D11_MAPPED_SUBRESOURCE mapped {};
    if (SUCCEEDED(context_->Map(constant_buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    {
        *static_cast<QuadConstants*>(mapped.pData) = constants;
        context_->Unmap(constant_buffer_.Get(), 0);
    }
}

int D3D11Renderer::FindSlotIndex(size_t frame_index) const
{
    if (frame_index >= frame_to_slot_.size())
        return -1;
    const int slot_index = frame_to_slot_[frame_index];
    if (slot_index < 0 || static_cast<size_t>(slot_index) >= slots_.size())
        return -1;

    const auto& slot = slots_[static_cast<size_t>(slot_index)];
    if (slot.frame_index != frame_index || !slot.srv)
        return -1;
    return slot_index;
}

int D3D11Renderer::AcquireSlotIndex(int width, int height)
{
    for (size_t i = 0; i < slots_.size(); ++i)
    {
        if (slots_[i].frame_index == static_cast<size_t>(-1))
            return static_cast<int>(i);
    }

    auto it = std::min_element(
        slots_.begin(),
        slots_.end(),
        [](const TextureSlot& a, const TextureSlot& b) { return a.last_used < b.last_used; });

    const int index = static_cast<int>(std::distance(slots_.begin(), it));
    if (it->frame_index != static_cast<size_t>(-1) && it->frame_index < frame_to_slot_.size())
        frame_to_slot_[it->frame_index] = -1;
    if (it->width != width || it->height != height)
    {
        it->texture.Reset();
        it->srv.Reset();
        it->width = 0;
        it->height = 0;
    }
    it->frame_index = static_cast<size_t>(-1);
    return index;
}
