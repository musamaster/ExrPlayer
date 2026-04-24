#include "d3d12_renderer.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace
{
std::wstring Widen(const char* text)
{
    if (!text) return L"";
    return std::wstring(text, text + std::strlen(text));
}

struct QuadConstants
{
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    float pad0 = 0.0f;
    float pad1 = 0.0f;
};

constexpr const char* kVertexShader = R"(
cbuffer QuadConstants : register(b0)
{
    float2 scale;
    float2 padding;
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
}

bool D3D12Renderer::Initialize(HWND hwnd, std::wstring& error)
{
    hwnd_ = hwnd;
    slots_.assign(128, {});
    frame_to_slot_.clear();

    if (!CreateDevice(error)) return false;
    if (!CreateQueues(error)) return false;
    if (!CreateSwapChain(error)) return false;
    if (!CreateDescriptors(error)) return false;
    if (!CreatePipeline(error)) return false;
    if (!CreateFrameContexts(error)) return false;
    CreateRenderTargets();

    RECT rc {};
    GetClientRect(hwnd_, &rc);
    Resize(static_cast<uint32_t>(std::max(1L, rc.right - rc.left)),
           static_cast<uint32_t>(std::max(1L, rc.bottom - rc.top)));
    return true;
}

void D3D12Renderer::ConfigureFrameCapacity(int frame_width, int frame_height, size_t total_frames, size_t capacity_hint)
{
    std::scoped_lock lock(cache_mutex_, graphics_mutex_, copy_mutex_);
    frame_width_ = frame_width;
    frame_height_ = frame_height;
    size_t desired = EstimateFrameCapacity(frame_width, frame_height, total_frames);
    if (capacity_hint > 0)
        desired = std::min(desired, capacity_hint);
    const bool same_slot_count = desired != 0 && desired == slots_.size();
    const bool same_frame_count = frame_to_slot_.size() == total_frames;
    if (same_slot_count && same_frame_count)
        return;

    FlushGraphics();
    FlushCopy();
    slots_.assign(std::max<size_t>(desired, 1), {});
    frame_to_slot_.assign(total_frames, -1);
    std::wstring ignored_error;
    CreateDescriptors(ignored_error);
}

size_t D3D12Renderer::FrameCapacity() const
{
    std::shared_lock lock(cache_mutex_);
    return slots_.size();
}

size_t D3D12Renderer::ResidentFrameCount() const
{
    std::shared_lock lock(cache_mutex_);
    size_t count = 0;
    for (const auto& slot : slots_)
    {
        if (slot.frame_index != static_cast<size_t>(-1) && slot.resident)
            ++count;
    }
    return count;
}

bool D3D12Renderer::HasFrame(size_t frame_index) const
{
    std::shared_lock lock(cache_mutex_);
    const int slot_index = FindSlotIndex(frame_index);
    return slot_index >= 0 && slots_[static_cast<size_t>(slot_index)].resident;
}

bool D3D12Renderer::TouchFrame(size_t frame_index)
{
    std::unique_lock lock(cache_mutex_);
    const int slot_index = FindSlotIndex(frame_index);
    if (slot_index < 0 || !slots_[static_cast<size_t>(slot_index)].resident)
        return false;
    slots_[static_cast<size_t>(slot_index)].last_used = ++use_counter_;
    return true;
}

void D3D12Renderer::Resize(uint32_t width, uint32_t height)
{
    std::scoped_lock lock(graphics_mutex_);
    if (!swap_chain_) return;

    width = std::max<uint32_t>(width, 1u);
    height = std::max<uint32_t>(height, 1u);
    if (width == backbuffer_width_ && height == backbuffer_height_ && backbuffers_[0])
        return;

    FlushGraphics();
    for (auto& backbuffer : backbuffers_)
        backbuffer.Reset();

    backbuffer_width_ = width;
    backbuffer_height_ = height;
    swap_chain_->ResizeBuffers(kBackBufferCount, backbuffer_width_, backbuffer_height_, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    CreateRenderTargets();
}

bool D3D12Renderer::UploadFrame(size_t frame_index, const DecodedFrame& frame, std::wstring& error)
{
    error.clear();
    if (!device_ || !copy_queue_ || !copy_list_)
    {
        error = L"D3D12 device is not initialized.";
        return false;
    }
    if (frame.rgba_half.empty())
    {
        error = L"Frame does not contain uploadable pixel data.";
        return false;
    }

    int slot_index = -1;
    {
        std::unique_lock cache_lock(cache_mutex_);
        const int existing = FindSlotIndex(frame_index);
        slot_index = (existing >= 0) ? existing : AcquireSlotIndex(frame.width, frame.height);
    }

    TextureSlot* slot_ptr = nullptr;
    {
        std::unique_lock cache_lock(cache_mutex_);
        slot_ptr = &slots_[static_cast<size_t>(slot_index)];
        if (!slot_ptr->texture)
        {
            D3D12_HEAP_PROPERTIES default_heap {};
            default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;

            D3D12_RESOURCE_DESC texture_desc {};
            texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            texture_desc.Width = static_cast<UINT64>(frame.width);
            texture_desc.Height = static_cast<UINT>(frame.height);
            texture_desc.DepthOrArraySize = 1;
            texture_desc.MipLevels = 1;
            texture_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            texture_desc.SampleDesc.Count = 1;
            texture_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            texture_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

            HRESULT hr = device_->CreateCommittedResource(
                &default_heap,
                D3D12_HEAP_FLAG_NONE,
                &texture_desc,
                D3D12_RESOURCE_STATE_COMMON,
                nullptr,
                IID_PPV_ARGS(slot_ptr->texture.ReleaseAndGetAddressOf()));
            if (FAILED(hr))
            {
                error = L"CreateCommittedResource failed for texture.";
                return false;
            }

            UINT64 upload_size = 0;
            device_->GetCopyableFootprints(&texture_desc, 0, 1, 0, nullptr, nullptr, nullptr, &upload_size);

            D3D12_HEAP_PROPERTIES upload_heap {};
            upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC upload_desc {};
            upload_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            upload_desc.Width = upload_size;
            upload_desc.Height = 1;
            upload_desc.DepthOrArraySize = 1;
            upload_desc.MipLevels = 1;
            upload_desc.SampleDesc.Count = 1;
            upload_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            hr = device_->CreateCommittedResource(
                &upload_heap,
                D3D12_HEAP_FLAG_NONE,
                &upload_desc,
                D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr,
                IID_PPV_ARGS(slot_ptr->upload.ReleaseAndGetAddressOf()));
            if (FAILED(hr))
            {
                error = L"CreateCommittedResource failed for upload buffer.";
                return false;
            }

            D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc {};
            srv_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv_desc.Texture2D.MipLevels = 1;
            slot_ptr->srv_index = static_cast<UINT>(slot_index);
            device_->CreateShaderResourceView(slot_ptr->texture.Get(), &srv_desc, SrvCpuHandle(slot_ptr->srv_index));

            slot_ptr->width = frame.width;
            slot_ptr->height = frame.height;
            slot_ptr->state = D3D12_RESOURCE_STATE_COMMON;
        }
    }

    std::scoped_lock copy_lock(copy_mutex_);
    copy_allocator_->Reset();
    copy_list_->Reset(copy_allocator_.Get(), nullptr);

    D3D12_RESOURCE_DESC texture_desc = slot_ptr->texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint {};
    UINT num_rows = 0;
    UINT64 row_bytes = 0;
    UINT64 total_bytes = 0;
    device_->GetCopyableFootprints(&texture_desc, 0, 1, 0, &footprint, &num_rows, &row_bytes, &total_bytes);

    uint8_t* mapped = nullptr;
    D3D12_RANGE read_range { 0, 0 };
    if (FAILED(slot_ptr->upload->Map(0, &read_range, reinterpret_cast<void**>(&mapped))))
    {
        error = L"Map failed for upload buffer.";
        return false;
    }

    const uint8_t* src = reinterpret_cast<const uint8_t*>(frame.rgba_half.data());
    for (UINT row = 0; row < num_rows; ++row)
    {
        std::memcpy(
            mapped + footprint.Offset + (static_cast<size_t>(row) * footprint.Footprint.RowPitch),
            src + (static_cast<size_t>(row) * static_cast<size_t>(frame.width) * 8ull),
            static_cast<size_t>(frame.width) * 8ull);
    }
    slot_ptr->upload->Unmap(0, nullptr);

    if (slot_ptr->state != D3D12_RESOURCE_STATE_COPY_DEST)
    {
        D3D12_RESOURCE_BARRIER to_copy {};
        to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy.Transition.pResource = slot_ptr->texture.Get();
        to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_copy.Transition.StateBefore = slot_ptr->state;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        copy_list_->ResourceBarrier(1, &to_copy);
    }

    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = slot_ptr->texture.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION src_loc {};
    src_loc.pResource = slot_ptr->upload.Get();
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = footprint;

    copy_list_->CopyTextureRegion(&dst, 0, 0, 0, &src_loc, nullptr);

    D3D12_RESOURCE_BARRIER to_shader {};
    to_shader.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_shader.Transition.pResource = slot_ptr->texture.Get();
    to_shader.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_shader.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_shader.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    copy_list_->ResourceBarrier(1, &to_shader);

    copy_list_->Close();
    ID3D12CommandList* lists[] = { copy_list_.Get() };
    copy_queue_->ExecuteCommandLists(1, lists);
    ++copy_fence_value_;
    copy_queue_->Signal(copy_fence_.Get(), copy_fence_value_);

    {
        std::unique_lock cache_lock(cache_mutex_);
        auto& slot = slots_[static_cast<size_t>(slot_index)];
        slot.frame_index = frame_index;
        slot.last_used = ++use_counter_;
        slot.width = frame.width;
        slot.height = frame.height;
        slot.ready_fence = copy_fence_value_;
        slot.resident = true;
        slot.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (frame_index < frame_to_slot_.size())
            frame_to_slot_[frame_index] = slot_index;
    }
    return true;
}

void D3D12Renderer::Render(size_t frame_index)
{
    const auto started = std::chrono::high_resolution_clock::now();
    int slot_index = -1;
    uint64_t ready_fence = 0;
    int texture_width = 0;
    int texture_height = 0;
    {
        std::unique_lock cache_lock(cache_mutex_);
        slot_index = FindSlotIndex(frame_index);
        if (slot_index >= 0)
        {
            auto& slot = slots_[static_cast<size_t>(slot_index)];
            slot.last_used = ++use_counter_;
            ready_fence = slot.ready_fence;
            texture_width = slot.width;
            texture_height = slot.height;
        }
    }

    std::scoped_lock graphics_lock(graphics_mutex_);
    if (!device_ || !graphics_queue_ || !swap_chain_) return;

    const UINT frame_idx = CurrentBackBufferIndex();
    WaitForFrame(frame_idx);

    if (ready_fence > 0)
        graphics_queue_->Wait(copy_fence_.Get(), ready_fence);

    frame_contexts_[frame_idx].allocator->Reset();
    graphics_list_->Reset(frame_contexts_[frame_idx].allocator.Get(), pipeline_state_.Get());

    D3D12_RESOURCE_BARRIER to_render {};
    to_render.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_render.Transition.pResource = backbuffers_[frame_idx].Get();
    to_render.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_render.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    to_render.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    graphics_list_->ResourceBarrier(1, &to_render);

    D3D12_VIEWPORT viewport {};
    viewport.Width = static_cast<float>(backbuffer_width_);
    viewport.Height = static_cast<float>(backbuffer_height_);
    viewport.MaxDepth = 1.0f;
    D3D12_RECT scissor { 0, 0, static_cast<LONG>(backbuffer_width_), static_cast<LONG>(backbuffer_height_) };
    graphics_list_->RSSetViewports(1, &viewport);
    graphics_list_->RSSetScissorRects(1, &scissor);

    const auto rtv = RtvHandle(frame_idx);
    const std::array<float, 4> clear_color { 0.02f, 0.02f, 0.025f, 1.0f };
    graphics_list_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    graphics_list_->ClearRenderTargetView(rtv, clear_color.data(), 0, nullptr);

    if (slot_index >= 0)
    {
        QuadConstants constants {};
        const float target_aspect = static_cast<float>(backbuffer_width_) / static_cast<float>(std::max(backbuffer_height_, 1u));
        const float image_aspect = static_cast<float>(std::max(texture_width, 1)) / static_cast<float>(std::max(texture_height, 1));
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

        graphics_list_->SetGraphicsRootSignature(root_signature_.Get());
        ID3D12DescriptorHeap* heaps[] = { srv_heap_.Get() };
        graphics_list_->SetDescriptorHeaps(1, heaps);
        graphics_list_->SetGraphicsRoot32BitConstants(0, 4, &constants, 0);
        graphics_list_->SetGraphicsRootDescriptorTable(1, SrvGpuHandle(static_cast<UINT>(slot_index)));
        graphics_list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        graphics_list_->DrawInstanced(4, 1, 0, 0);
    }

    D3D12_RESOURCE_BARRIER to_present {};
    to_present.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_present.Transition.pResource = backbuffers_[frame_idx].Get();
    to_present.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_present.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    to_present.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    graphics_list_->ResourceBarrier(1, &to_present);

    graphics_list_->Close();
    ID3D12CommandList* lists[] = { graphics_list_.Get() };
    graphics_queue_->ExecuteCommandLists(1, lists);
    swap_chain_->Present(0, 0);

    ++graphics_fence_value_;
    graphics_queue_->Signal(graphics_fence_.Get(), graphics_fence_value_);
    frame_contexts_[frame_idx].fence_value = graphics_fence_value_;

    const auto ended = std::chrono::high_resolution_clock::now();
    const double render_ms = std::chrono::duration<double, std::milli>(ended - started).count();
    render_stats_.last_render_ms = render_ms;
    render_stats_.max_render_ms = std::max(render_stats_.max_render_ms, render_ms);
    render_stats_.avg_render_ms =
        ((render_stats_.avg_render_ms * static_cast<double>(render_stats_.render_count)) + render_ms) /
        static_cast<double>(render_stats_.render_count + 1);
    ++render_stats_.render_count;
}

D3D12Renderer::RenderStats D3D12Renderer::GetRenderStats() const
{
    std::scoped_lock lock(graphics_mutex_);
    return render_stats_;
}

bool D3D12Renderer::CreateDevice(std::wstring& error)
{
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr))
    {
        error = L"CreateDXGIFactory1 failed.";
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory_->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 desc {};
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device_.ReleaseAndGetAddressOf()))))
            return true;
    }

    error = L"D3D12CreateDevice failed.";
    return false;
}

bool D3D12Renderer::CreateQueues(std::wstring& error)
{
    D3D12_COMMAND_QUEUE_DESC graphics_desc {};
    graphics_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device_->CreateCommandQueue(&graphics_desc, IID_PPV_ARGS(graphics_queue_.ReleaseAndGetAddressOf()))))
    {
        error = L"CreateCommandQueue failed for graphics.";
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC copy_desc {};
    copy_desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (FAILED(device_->CreateCommandQueue(&copy_desc, IID_PPV_ARGS(copy_queue_.ReleaseAndGetAddressOf()))))
    {
        error = L"CreateCommandQueue failed for copy.";
        return false;
    }

    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(graphics_fence_.ReleaseAndGetAddressOf()))) ||
        FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(copy_fence_.ReleaseAndGetAddressOf()))))
    {
        error = L"CreateFence failed.";
        return false;
    }

    graphics_fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    copy_fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return graphics_fence_event_ && copy_fence_event_;
}

bool D3D12Renderer::CreateSwapChain(std::wstring& error)
{
    DXGI_SWAP_CHAIN_DESC1 desc {};
    desc.BufferCount = kBackBufferCount;
    desc.Width = backbuffer_width_;
    desc.Height = backbuffer_height_;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.SampleDesc.Count = 1;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_chain1;
    HRESULT hr = factory_->CreateSwapChainForHwnd(
        graphics_queue_.Get(),
        hwnd_,
        &desc,
        nullptr,
        nullptr,
        swap_chain1.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = L"CreateSwapChainForHwnd failed.";
        return false;
    }

    swap_chain1.As(&swap_chain_);
    return true;
}

bool D3D12Renderer::CreateDescriptors(std::wstring& error)
{
    rtv_heap_.Reset();
    srv_heap_.Reset();

    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc {};
    rtv_desc.NumDescriptors = kBackBufferCount;
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    if (FAILED(device_->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(rtv_heap_.ReleaseAndGetAddressOf()))))
    {
        error = L"CreateDescriptorHeap failed for RTV.";
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC srv_desc {};
    srv_desc.NumDescriptors = static_cast<UINT>(std::max<size_t>(1, slots_.size()));
    srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(srv_heap_.ReleaseAndGetAddressOf()))))
    {
        error = L"CreateDescriptorHeap failed for SRV.";
        return false;
    }

    rtv_descriptor_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    cbv_srv_uav_descriptor_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

bool D3D12Renderer::CreatePipeline(std::wstring& error)
{
    Microsoft::WRL::ComPtr<ID3DBlob> vs_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> ps_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> err_blob;

    HRESULT hr = D3DCompile(kVertexShader, std::strlen(kVertexShader), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, vs_blob.GetAddressOf(), err_blob.GetAddressOf());
    if (FAILED(hr))
    {
        error = L"Vertex shader compile failed: " + Widen(err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
        return false;
    }

    err_blob.Reset();
    hr = D3DCompile(kPixelShader, std::strlen(kPixelShader), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, ps_blob.GetAddressOf(), err_blob.GetAddressOf());
    if (FAILED(hr))
    {
        error = L"Pixel shader compile failed: " + Widen(err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
        return false;
    }

    D3D12_DESCRIPTOR_RANGE range {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[2] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 4;
    params[0].Constants.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ShaderRegister = 0;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC root_desc {};
    root_desc.NumParameters = 2;
    root_desc.pParameters = params;
    root_desc.NumStaticSamplers = 1;
    root_desc.pStaticSamplers = &sampler;
    root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    Microsoft::WRL::ComPtr<ID3DBlob> sig_blob;
    err_blob.Reset();
    hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, sig_blob.GetAddressOf(), err_blob.GetAddressOf());
    if (FAILED(hr))
    {
        error = L"D3D12SerializeRootSignature failed: " + Widen(err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
        return false;
    }

    hr = device_->CreateRootSignature(0, sig_blob->GetBufferPointer(), sig_blob->GetBufferSize(), IID_PPV_ARGS(root_signature_.ReleaseAndGetAddressOf()));
    if (FAILED(hr))
    {
        error = L"CreateRootSignature failed.";
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso {};
    pso.pRootSignature = root_signature_.Get();
    pso.VS = { vs_blob->GetBufferPointer(), vs_blob->GetBufferSize() };
    pso.PS = { ps_blob->GetBufferPointer(), ps_blob->GetBufferSize() };
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso.SampleDesc.Count = 1;

    hr = device_->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(pipeline_state_.ReleaseAndGetAddressOf()));
    if (FAILED(hr))
    {
        error = L"CreateGraphicsPipelineState failed.";
        return false;
    }
    return true;
}

bool D3D12Renderer::CreateFrameContexts(std::wstring& error)
{
    for (auto& context : frame_contexts_)
    {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(context.allocator.ReleaseAndGetAddressOf()))))
        {
            error = L"CreateCommandAllocator failed for graphics.";
            return false;
        }
    }
    if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(copy_allocator_.ReleaseAndGetAddressOf()))))
    {
        error = L"CreateCommandAllocator failed for copy.";
        return false;
    }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frame_contexts_[0].allocator.Get(), pipeline_state_.Get(), IID_PPV_ARGS(graphics_list_.ReleaseAndGetAddressOf()))) ||
        FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, copy_allocator_.Get(), nullptr, IID_PPV_ARGS(copy_list_.ReleaseAndGetAddressOf()))))
    {
        error = L"CreateCommandList failed.";
        return false;
    }
    graphics_list_->Close();
    copy_list_->Close();
    return true;
}

void D3D12Renderer::CreateRenderTargets()
{
    for (UINT i = 0; i < kBackBufferCount; ++i)
    {
        swap_chain_->GetBuffer(i, IID_PPV_ARGS(backbuffers_[i].ReleaseAndGetAddressOf()));
        device_->CreateRenderTargetView(backbuffers_[i].Get(), nullptr, RtvHandle(i));
    }
}

void D3D12Renderer::WaitForFrame(UINT frame_index)
{
    const uint64_t fence_value = frame_contexts_[frame_index].fence_value;
    if (fence_value == 0 || graphics_fence_->GetCompletedValue() >= fence_value)
        return;
    graphics_fence_->SetEventOnCompletion(fence_value, graphics_fence_event_);
    WaitForSingleObject(graphics_fence_event_, INFINITE);
}

void D3D12Renderer::FlushGraphics()
{
    if (!graphics_queue_ || !graphics_fence_) return;
    ++graphics_fence_value_;
    graphics_queue_->Signal(graphics_fence_.Get(), graphics_fence_value_);
    graphics_fence_->SetEventOnCompletion(graphics_fence_value_, graphics_fence_event_);
    WaitForSingleObject(graphics_fence_event_, INFINITE);
}

void D3D12Renderer::FlushCopy()
{
    if (!copy_queue_ || !copy_fence_) return;
    ++copy_fence_value_;
    copy_queue_->Signal(copy_fence_.Get(), copy_fence_value_);
    copy_fence_->SetEventOnCompletion(copy_fence_value_, copy_fence_event_);
    WaitForSingleObject(copy_fence_event_, INFINITE);
}

UINT D3D12Renderer::CurrentBackBufferIndex() const
{
    return swap_chain_ ? swap_chain_->GetCurrentBackBufferIndex() : 0;
}

void D3D12Renderer::UpdateAspectConstants(int, int, UINT)
{
}

size_t D3D12Renderer::EstimateFrameCapacity(int frame_width, int frame_height, size_t total_frames) const
{
    if (!device_ || frame_width <= 0 || frame_height <= 0)
        return std::min<size_t>(128, std::max<size_t>(32, total_frames));

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc {};
    if (!factory_ || FAILED(factory_->EnumAdapters(0, adapter.ReleaseAndGetAddressOf())) || FAILED(adapter->GetDesc(&desc)))
        return std::min<size_t>(128, std::max<size_t>(32, total_frames));

    const size_t bytes_per_frame = static_cast<size_t>(frame_width) * static_cast<size_t>(frame_height) * 8u;
    if (bytes_per_frame == 0)
        return std::min<size_t>(128, std::max<size_t>(32, total_frames));

    const size_t usable_vram = static_cast<size_t>(desc.DedicatedVideoMemory * 85ull / 100ull);
    const size_t vram_frames = usable_vram / bytes_per_frame;
    return std::min(total_frames, std::clamp<size_t>(vram_frames, 64, 1024));
}

int D3D12Renderer::FindSlotIndex(size_t frame_index) const
{
    if (frame_index >= frame_to_slot_.size())
        return -1;
    const int slot_index = frame_to_slot_[frame_index];
    if (slot_index < 0 || static_cast<size_t>(slot_index) >= slots_.size())
        return -1;
    const auto& slot = slots_[static_cast<size_t>(slot_index)];
    if (slot.frame_index != frame_index)
        return -1;
    return slot_index;
}

int D3D12Renderer::AcquireSlotIndex(int width, int height)
{
    for (size_t i = 0; i < slots_.size(); ++i)
    {
        if (slots_[i].frame_index == static_cast<size_t>(-1))
            return static_cast<int>(i);
    }

    auto it = std::min_element(slots_.begin(), slots_.end(), [](const TextureSlot& a, const TextureSlot& b) {
        return a.last_used < b.last_used;
    });
    const int index = static_cast<int>(std::distance(slots_.begin(), it));
    if (it->frame_index != static_cast<size_t>(-1) && it->frame_index < frame_to_slot_.size())
        frame_to_slot_[it->frame_index] = -1;
    if (it->width != width || it->height != height)
    {
        it->texture.Reset();
        it->upload.Reset();
        it->width = 0;
        it->height = 0;
        it->state = D3D12_RESOURCE_STATE_COMMON;
    }
    it->frame_index = static_cast<size_t>(-1);
    it->resident = false;
    it->ready_fence = 0;
    return index;
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12Renderer::RtvHandle(UINT index) const
{
    auto handle = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index) * static_cast<SIZE_T>(rtv_descriptor_size_);
    return handle;
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12Renderer::SrvCpuHandle(UINT index) const
{
    auto handle = srv_heap_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index) * static_cast<SIZE_T>(cbv_srv_uav_descriptor_size_);
    return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Renderer::SrvGpuHandle(UINT index) const
{
    auto handle = srv_heap_->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<UINT64>(index) * static_cast<UINT64>(cbv_srv_uav_descriptor_size_);
    return handle;
}
