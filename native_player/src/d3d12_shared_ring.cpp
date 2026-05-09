#include "d3d12_shared_ring.h"
#include "cuda_tonemap.h"
#include "dwab_stream_protocol.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <d3dcompiler.h>
#include <filesystem>
#include <sstream>
#include <string>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace
{
constexpr UINT kBcBlockSize = 4;

struct ShaderConstants
{
    float screen_size_rcp[2] = {};
    uint32_t texture_size_in_blocks[2] = {};
    float texture_size_rcp[2] = {};
    float texel_bias[2] = {};
    float texel_scale = 1.0f;
    float exposure = 1.0f;
    uint32_t blit_mode = 0;
    uint32_t padding = 0;
};

uint32_t DivideRoundUp(uint32_t value, uint32_t divisor)
{
    return (value + divisor - 1) / divisor;
}

uint32_t Align256(uint32_t value)
{
    return (value + 255u) & ~255u;
}

std::wstring HresultMessage(const wchar_t* stage, HRESULT hr)
{
    std::wstringstream ss;
    ss << stage << L" failed hr=0x" << std::hex << static_cast<unsigned long>(hr);
    return ss.str();
}

std::wstring SafeName(std::wstring text)
{
    for (wchar_t& ch : text)
    {
        const bool ok =
            (ch >= L'0' && ch <= L'9') ||
            (ch >= L'A' && ch <= L'Z') ||
            (ch >= L'a' && ch <= L'z') ||
            ch == L'_';
        if (!ok)
            ch = L'_';
    }
    return text.empty() ? L"Default" : text;
}

std::wstring LeafStreamName(const std::wstring& stream_name)
{
    const size_t slash = stream_name.find_last_of(L"\\/");
    return SafeName(slash == std::wstring::npos ? stream_name : stream_name.substr(slash + 1));
}

bool ValidateProtocolNameLength(const std::wstring& name, std::wstring& error)
{
    if (name.size() < dwab_stream::kMaxNameChars)
        return true;

    std::wstringstream ss;
    ss << L"Shared texture name is too long for protocol buffer: length="
       << name.size() << L" capacity=" << (dwab_stream::kMaxNameChars - 1)
       << L" name=" << name;
    error = ss.str();
    return false;
}

SECURITY_ATTRIBUTES MakeSharedSecurityAttributes(SECURITY_DESCRIPTOR& sd)
{
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE);
    SECURITY_ATTRIBUTES sa {};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = &sd;
    sa.bInheritHandle = FALSE;
    return sa;
}

std::filesystem::path ModuleDirectory()
{
    wchar_t path[MAX_PATH] = {};
    const DWORD count = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (count == 0 || count >= MAX_PATH)
        return {};
    return std::filesystem::path(path).parent_path();
}

std::filesystem::path FindCompressorShader()
{
    const std::filesystem::path exe_shader = ModuleDirectory() / L"compress.hlsl";
    if (std::filesystem::exists(exe_shader))
        return exe_shader;

    const std::filesystem::path dev_shader =
        std::filesystem::current_path() / L"native_player" / L"third_party" /
        L"GPURealTimeBC6H" / L"bin" / L"compress.hlsl";
    if (std::filesystem::exists(dev_shader))
        return dev_shader;

    return exe_shader;
}

std::wstring BlobMessage(ID3DBlob* blob)
{
    if (!blob || !blob->GetBufferPointer() || blob->GetBufferSize() == 0)
        return {};
    const char* text = static_cast<const char*>(blob->GetBufferPointer());
    return std::wstring(text, text + std::strlen(text));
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
}

bool D3D12SharedTextureRing::Initialize(
    int width,
    int height,
    size_t slot_count,
    const std::wstring& stream_name,
    OutputFormat output_format,
    int bc6_quality,
    std::wstring& error)
{
    Shutdown();
    if (width <= 0 || height <= 0 || slot_count == 0)
    {
        error = L"Invalid D3D12 ring dimensions or slot count.";
        return false;
    }

    width_ = width;
    height_ = height;
    block_width_ = static_cast<int>(DivideRoundUp(static_cast<uint32_t>(width_), kBcBlockSize));
    block_height_ = static_cast<int>(DivideRoundUp(static_cast<uint32_t>(height_), kBcBlockSize));
    stream_name_ = stream_name;
    output_format_ = output_format;
    bc6_quality_ = std::clamp(bc6_quality, 0, 1);
    if (!CreateDevice(error))
        return false;

    slots_.resize(slot_count);
    for (size_t i = 0; i < slots_.size(); ++i)
    {
        slots_[i].info.shared_name = L"Local\\DwabTexture_" + LeafStreamName(stream_name_) + L"_" + std::to_wstring(i);
        if (!ValidateProtocolNameLength(slots_[i].info.shared_name, error))
            return false;
    }

    for (size_t i = 0; i < slots_.size(); ++i)
    {
        if (!CreateSlot(i, slots_[i], stream_name_, error))
            return false;
    }
    return true;
}

void D3D12SharedTextureRing::Shutdown()
{
    if (queue_ && fence_)
    {
        std::wstring ignored;
        ExecuteAndWait(ignored);
    }
    if (source_cuda_interop_)
    {
        CudaDestroyD3D12TextureInterop(source_cuda_interop_);
        source_cuda_interop_ = nullptr;
    }
    if (mapped_constants_ && constant_buffer_)
    {
        constant_buffer_->Unmap(0, nullptr);
        mapped_constants_ = nullptr;
    }
    if (source_shared_handle_)
    {
        CloseHandle(source_shared_handle_);
        source_shared_handle_ = nullptr;
    }
    for (Slot& slot : slots_)
    {
        if (slot.shared_handle)
        {
            CloseHandle(slot.shared_handle);
            slot.shared_handle = nullptr;
        }
        slot.texture.Reset();
        slot.info = {};
    }
    slots_.clear();
    constant_buffer_.Reset();
    upload_buffer_.Reset();
    readback_buffer_.Reset();
    copy_buffer_.Reset();
    compress_target_.Reset();
    source_texture_.Reset();
    descriptor_heap_.Reset();
    pipeline_state_.Reset();
    root_signature_.Reset();
    command_list_.Reset();
    allocator_.Reset();
    queue_.Reset();
    command_list_type_ = D3D12_COMMAND_LIST_TYPE_DIRECT;
    fence_.Reset();
    if (fence_event_)
    {
        CloseHandle(fence_event_);
        fence_event_ = nullptr;
    }
    device_.Reset();
    width_ = 0;
    height_ = 0;
    block_width_ = 0;
    block_height_ = 0;
    copy_row_pitch_ = 0;
    copy_buffer_size_ = 0;
    source_allocation_size_ = 0;
    upload_count_ = 0;
    last_upload_ms_ = 0.0;
    last_reconstruct_ms_ = 0.0;
    last_cuda_copy_ms_ = 0.0;
    last_bc6_dispatch_ms_ = 0.0;
    last_gpu_wait_ms_ = 0.0;
    stream_name_.clear();
    output_format_ = OutputFormat::Bc6u;
    bc6_quality_ = 1;
}

DXGI_FORMAT D3D12SharedTextureRing::DxgiFormat() const
{
    return output_format_ == OutputFormat::Bc6u ? DXGI_FORMAT_BC6H_UF16 : DXGI_FORMAT_R16G16B16A16_FLOAT;
}

bool D3D12SharedTextureRing::CreateDevice(std::wstring& error)
{
    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"D3D12CreateDevice", hr);
        return false;
    }

    command_list_type_ = output_format_ == OutputFormat::Bc6u
        ? D3D12_COMMAND_LIST_TYPE_COMPUTE
        : D3D12_COMMAND_LIST_TYPE_DIRECT;

    D3D12_COMMAND_QUEUE_DESC queue_desc {};
    queue_desc.Type = command_list_type_;
    queue_desc.Priority = -1;
    hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue_.GetAddressOf()));
    if (FAILED(hr))
    {
        queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue_.GetAddressOf()));
    }
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateCommandQueue(BC6H)", hr);
        return false;
    }
    hr = device_->CreateCommandAllocator(command_list_type_, IID_PPV_ARGS(allocator_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateCommandAllocator(BC6H)", hr);
        return false;
    }
    hr = device_->CreateCommandList(0, command_list_type_, allocator_.Get(), nullptr, IID_PPV_ARGS(command_list_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateCommandList(BC6H)", hr);
        return false;
    }
    command_list_->Close();

    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateFence(BC6H)", hr);
        return false;
    }
    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_event_)
    {
        error = L"CreateEventW(BC6H fence) failed.";
        return false;
    }

    return CreateUploadResources(error);
}

bool D3D12SharedTextureRing::CompileCompressor(std::wstring& error)
{
    if (pipeline_state_)
        return true;

    // QUALITY=1 is the repo's higher-quality preset, comparable to "normal" offline BC6 compression.
    const std::string quality = std::to_string(std::clamp(bc6_quality_, 0, 1));
    const D3D_SHADER_MACRO macros[] {
        { "QUALITY", quality.c_str() },
        { nullptr, nullptr }
    };
    Microsoft::WRL::ComPtr<ID3DBlob> shader_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> error_blob;
    HRESULT hr = D3DCompileFromFile(
        FindCompressorShader().c_str(),
        macros,
        D3D_COMPILE_STANDARD_FILE_INCLUDE,
        "CSMain",
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        shader_blob.GetAddressOf(),
        error_blob.GetAddressOf());
    if (FAILED(hr))
    {
        error = HresultMessage(L"D3DCompileFromFile(compress.hlsl)", hr);
        const std::wstring details = BlobMessage(error_blob.Get());
        if (!details.empty())
            error += L": " + details;
        return false;
    }

    D3D12_DESCRIPTOR_RANGE ranges[2] {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[3] {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &ranges[0];
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &ranges[1];
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[2].Descriptor.ShaderRegister = 0;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC sampler {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ShaderRegister = 0;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_ROOT_SIGNATURE_DESC root_desc {};
    root_desc.NumParameters = static_cast<UINT>(sizeof(params) / sizeof(params[0]));
    root_desc.pParameters = params;
    root_desc.NumStaticSamplers = 1;
    root_desc.pStaticSamplers = &sampler;

    Microsoft::WRL::ComPtr<ID3DBlob> root_blob;
    hr = D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, root_blob.GetAddressOf(), error_blob.ReleaseAndGetAddressOf());
    if (FAILED(hr))
    {
        error = HresultMessage(L"D3D12SerializeRootSignature(BC6H)", hr);
        return false;
    }
    hr = device_->CreateRootSignature(0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(), IID_PPV_ARGS(root_signature_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateRootSignature(BC6H)", hr);
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso {};
    pso.pRootSignature = root_signature_.Get();
    pso.CS.pShaderBytecode = shader_blob->GetBufferPointer();
    pso.CS.BytecodeLength = shader_blob->GetBufferSize();
    hr = device_->CreateComputePipelineState(&pso, IID_PPV_ARGS(pipeline_state_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateComputePipelineState(BC6H)", hr);
        return false;
    }
    return true;
}

bool D3D12SharedTextureRing::CreateUploadResources(std::wstring& error)
{
    if (output_format_ == OutputFormat::Bc6u && !CompileCompressor(error))
        return false;

    D3D12_HEAP_PROPERTIES default_heap {};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC source_desc {};
    source_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    source_desc.Width = static_cast<UINT64>(width_);
    source_desc.Height = static_cast<UINT>(height_);
    source_desc.DepthOrArraySize = 1;
    source_desc.MipLevels = 1;
    source_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    source_desc.SampleDesc.Count = 1;
    source_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    HRESULT hr = device_->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_SHARED, &source_desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(source_texture_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateCommittedResource(BC6H source)", hr);
        return false;
    }
    const D3D12_RESOURCE_ALLOCATION_INFO source_alloc = device_->GetResourceAllocationInfo(0, 1, &source_desc);
    source_allocation_size_ = source_alloc.SizeInBytes;
    hr = device_->CreateSharedHandle(source_texture_.Get(), nullptr, GENERIC_ALL, nullptr, &source_shared_handle_);
    if (FAILED(hr) || !source_shared_handle_)
    {
        error = HresultMessage(L"CreateSharedHandle(BC6H source)", hr);
        return false;
    }
    if (!CudaCreateD3D12TextureInterop(source_shared_handle_, source_allocation_size_, width_, height_, source_cuda_interop_, error))
        return false;

    if (output_format_ == OutputFormat::Bc6u)
    {
        D3D12_RESOURCE_DESC target_desc {};
        target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        target_desc.Width = static_cast<UINT64>(block_width_);
        target_desc.Height = static_cast<UINT>(block_height_);
        target_desc.DepthOrArraySize = 1;
        target_desc.MipLevels = 1;
        target_desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
        target_desc.SampleDesc.Count = 1;
        target_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hr = device_->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(compress_target_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommittedResource(BC6H blocks)", hr);
            return false;
        }
    }

    copy_row_pitch_ = output_format_ == OutputFormat::Bc6u
        ? Align256(static_cast<uint32_t>(block_width_) * 16u)
        : Align256(static_cast<uint32_t>(width_) * 8u);
    copy_buffer_size_ = static_cast<uint64_t>(copy_row_pitch_) * static_cast<uint64_t>(
        output_format_ == OutputFormat::Bc6u ? block_height_ : height_);
    D3D12_RESOURCE_DESC buffer_desc {};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = copy_buffer_size_;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = device_->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(copy_buffer_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateCommittedResource(BC6H copy buffer)", hr);
        return false;
    }

    if (output_format_ == OutputFormat::Bc6u)
    {
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc {};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = 2;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = device_->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(descriptor_heap_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateDescriptorHeap(BC6H)", hr);
            return false;
        }
        descriptor_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_CPU_DESCRIPTOR_HANDLE cpu = descriptor_heap_->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC srv {};
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(source_texture_.Get(), &srv, cpu);

        cpu.ptr += descriptor_stride_;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav {};
        uav.Format = DXGI_FORMAT_R32G32B32A32_UINT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(compress_target_.Get(), nullptr, &uav, cpu);
    }

    D3D12_HEAP_PROPERTIES upload_heap {};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    if (output_format_ == OutputFormat::Bc6u)
    {
        D3D12_HEAP_PROPERTIES readback_heap {};
        readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
        hr = device_->CreateCommittedResource(
            &readback_heap,
            D3D12_HEAP_FLAG_NONE,
            &buffer_desc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(readback_buffer_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommittedResource(BC6H readback buffer)", hr);
            return false;
        }

        hr = device_->CreateCommittedResource(
            &upload_heap,
            D3D12_HEAP_FLAG_NONE,
            &buffer_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr,
            IID_PPV_ARGS(upload_buffer_.GetAddressOf()));
        if (FAILED(hr))
        {
            error = HresultMessage(L"CreateCommittedResource(BC6H payload upload buffer)", hr);
            return false;
        }
    }

    D3D12_RESOURCE_DESC cb_desc = buffer_desc;
    cb_desc.Width = 256;
    hr = device_->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &cb_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(constant_buffer_.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateCommittedResource(BC6H constants)", hr);
        return false;
    }
    hr = constant_buffer_->Map(0, nullptr, reinterpret_cast<void**>(&mapped_constants_));
    if (FAILED(hr) || !mapped_constants_)
    {
        error = HresultMessage(L"Map(BC6H constants)", hr);
        return false;
    }
    return true;
}

bool D3D12SharedTextureRing::CreateSlot(size_t slot_index, Slot& slot, const std::wstring& stream_name, std::wstring& error)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = static_cast<UINT64>(width_);
    desc.Height = static_cast<UINT>(height_);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DxgiFormat();
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(slot.texture.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateCommittedResource(shared BC6H texture)", hr);
        return false;
    }

    const D3D12_RESOURCE_ALLOCATION_INFO allocation = device_->GetResourceAllocationInfo(0, 1, &desc);
    slot.allocation_size = allocation.SizeInBytes;
    if (slot.info.shared_name.empty())
        slot.info.shared_name = L"Local\\DwabTexture_" + LeafStreamName(stream_name) + L"_" + std::to_wstring(slot_index);
    if (!ValidateProtocolNameLength(slot.info.shared_name, error))
        return false;

    SECURITY_DESCRIPTOR sd {};
    SECURITY_ATTRIBUTES sa = MakeSharedSecurityAttributes(sd);
    hr = device_->CreateSharedHandle(slot.texture.Get(), &sa, GENERIC_ALL, slot.info.shared_name.c_str(), &slot.shared_handle);
    if (FAILED(hr) || !slot.shared_handle)
    {
        error = HresultMessage(L"CreateSharedHandle(texture)", hr);
        return false;
    }
    return true;
}

bool D3D12SharedTextureRing::EnsureSlotCreated(size_t slot_index, std::wstring& error)
{
    if (slot_index >= slots_.size())
    {
        error = L"D3D12 shared texture slot out of range.";
        return false;
    }
    Slot& slot = slots_[slot_index];
    if (slot.texture)
        return true;
    return CreateSlot(slot_index, slot, stream_name_, error);
}

bool D3D12SharedTextureRing::ExecuteAndWait(std::wstring& error)
{
    HRESULT hr = command_list_->Close();
    if (FAILED(hr))
    {
        error = HresultMessage(L"CommandList Close(BC6H)", hr);
        return false;
    }
    ID3D12CommandList* lists[] { command_list_.Get() };
    queue_->ExecuteCommandLists(1, lists);
    const uint64_t value = ++fence_value_;
    hr = queue_->Signal(fence_.Get(), value);
    if (FAILED(hr))
    {
        error = HresultMessage(L"Signal(BC6H fence)", hr);
        return false;
    }
    if (fence_->GetCompletedValue() < value)
    {
        hr = fence_->SetEventOnCompletion(value, fence_event_);
        if (FAILED(hr))
        {
            error = HresultMessage(L"SetEventOnCompletion(BC6H fence)", hr);
            return false;
        }
        WaitForSingleObject(fence_event_, INFINITE);
    }
    return true;
}

bool D3D12SharedTextureRing::OpenSharedFenceByName(
    const std::wstring& name,
    Microsoft::WRL::ComPtr<ID3D12Fence>& out_fence,
    std::wstring& error)
{
    out_fence.Reset();
    if (!device_)
    {
        error = L"D3D12 device is not initialized for shared fence open.";
        return false;
    }

    HANDLE shared_handle = nullptr;
    HRESULT hr = device_->OpenSharedHandleByName(name.c_str(), GENERIC_ALL, &shared_handle);
    if (FAILED(hr) || !shared_handle)
    {
        error = HresultMessage(L"OpenSharedHandleByName(player fence)", hr);
        return false;
    }

    hr = device_->OpenSharedHandle(shared_handle, IID_PPV_ARGS(out_fence.GetAddressOf()));
    CloseHandle(shared_handle);
    if (FAILED(hr) || !out_fence)
    {
        error = HresultMessage(L"OpenSharedHandle(player fence)", hr);
        return false;
    }
    return true;
}

bool D3D12SharedTextureRing::UploadPreparedCudaToSlot(
    size_t slot_index,
    int frame_index,
    const CudaDwabPreparedFrame& frame,
    std::vector<uint8_t>* out_bc6_payload,
    std::wstring& error)
{
    if (slot_index >= slots_.size())
    {
        error = L"D3D12 shared texture slot out of range.";
        return false;
    }
    if (frame.width != width_ || frame.height != height_)
    {
        error = L"Prepared frame dimensions do not match D3D12 shared ring.";
        return false;
    }
    if (out_bc6_payload)
        out_bc6_payload->clear();

    const auto started = std::chrono::high_resolution_clock::now();
    auto mark = started;
    const void* device_rgba_half = nullptr;
    int device_width = 0;
    int device_height = 0;
    if (!ReconstructPreparedDwabFrameCudaDevice(frame, device_rgba_half, device_width, device_height, error))
        return false;
    last_reconstruct_ms_ = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - mark).count();
    if (!EnsureSlotCreated(slot_index, error))
        return false;
    mark = std::chrono::high_resolution_clock::now();
    if (!CudaCopyRGBAHalfDeviceToD3D12Texture(source_cuda_interop_, device_rgba_half, device_width, device_height, error))
        return false;
    last_cuda_copy_ms_ = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - mark).count();

    if (output_format_ == OutputFormat::Rgba16Float)
    {
        HRESULT hr = allocator_->Reset();
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandAllocator Reset(RGBA16F)", hr);
            return false;
        }
        hr = command_list_->Reset(allocator_.Get(), nullptr);
        if (FAILED(hr))
        {
            error = HresultMessage(L"CommandList Reset(RGBA16F)", hr);
            return false;
        }

        D3D12_RESOURCE_BARRIER pre[] {
            Transition(source_texture_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
            Transition(slots_[slot_index].texture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
        };
        command_list_->ResourceBarrier(static_cast<UINT>(sizeof(pre) / sizeof(pre[0])), pre);

        command_list_->CopyResource(slots_[slot_index].texture.Get(), source_texture_.Get());

        D3D12_RESOURCE_BARRIER post[] {
            Transition(source_texture_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
            Transition(slots_[slot_index].texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)
        };
        command_list_->ResourceBarrier(static_cast<UINT>(sizeof(post) / sizeof(post[0])), post);

        mark = std::chrono::high_resolution_clock::now();
        if (!ExecuteAndWait(error))
            return false;
        last_gpu_wait_ms_ = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - mark).count();
        last_bc6_dispatch_ms_ = 0.0;

    Slot& slot = slots_[slot_index];
    slot.info.frame_index = frame_index;
    slot.info.ready = true;
    slot.info.upload_serial = ++upload_count_;
    last_upload_ms_ = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - started).count();
    return true;
}

    ShaderConstants constants {};
    constants.screen_size_rcp[0] = 1.0f / static_cast<float>(std::max(1, width_));
    constants.screen_size_rcp[1] = 1.0f / static_cast<float>(std::max(1, height_));
    constants.texture_size_in_blocks[0] = static_cast<uint32_t>(block_width_);
    constants.texture_size_in_blocks[1] = static_cast<uint32_t>(block_height_);
    constants.texture_size_rcp[0] = 1.0f / static_cast<float>(std::max(1, width_));
    constants.texture_size_rcp[1] = 1.0f / static_cast<float>(std::max(1, height_));
    constants.texel_scale = 1.0f;
    // Keep EXR -> BC6U as raw linear data. The compressor shader does not use
    // exposure/gamma/view-transform constants; display transforms live only in
    // the viewer pixel shader.
    constants.exposure = 1.0f;
    std::memcpy(mapped_constants_, &constants, sizeof(constants));

    HRESULT hr = allocator_->Reset();
    if (FAILED(hr))
    {
        error = HresultMessage(L"CommandAllocator Reset(BC6H)", hr);
        return false;
    }
    hr = command_list_->Reset(allocator_.Get(), pipeline_state_.Get());
    if (FAILED(hr))
    {
        error = HresultMessage(L"CommandList Reset(BC6H)", hr);
        return false;
    }

    D3D12_RESOURCE_BARRIER pre[] {
        Transition(source_texture_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        Transition(compress_target_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
    };
    command_list_->ResourceBarrier(static_cast<UINT>(sizeof(pre) / sizeof(pre[0])), pre);

    ID3D12DescriptorHeap* heaps[] { descriptor_heap_.Get() };
    command_list_->SetDescriptorHeaps(1, heaps);
    command_list_->SetComputeRootSignature(root_signature_.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = descriptor_heap_->GetGPUDescriptorHandleForHeapStart();
    command_list_->SetComputeRootDescriptorTable(0, gpu);
    gpu.ptr += descriptor_stride_;
    command_list_->SetComputeRootDescriptorTable(1, gpu);
    command_list_->SetComputeRootConstantBufferView(2, constant_buffer_->GetGPUVirtualAddress());
    command_list_->Dispatch(
        DivideRoundUp(static_cast<uint32_t>(block_width_), 8u),
        DivideRoundUp(static_cast<uint32_t>(block_height_), 8u),
        1);

    D3D12_RESOURCE_BARRIER uav {};
    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav.UAV.pResource = compress_target_.Get();
    command_list_->ResourceBarrier(1, &uav);

    D3D12_RESOURCE_BARRIER copy_pre[] {
        Transition(compress_target_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(copy_buffer_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
        Transition(slots_[slot_index].texture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
    };
    command_list_->ResourceBarrier(static_cast<UINT>(sizeof(copy_pre) / sizeof(copy_pre[0])), copy_pre);

    D3D12_TEXTURE_COPY_LOCATION src_tex {};
    src_tex.pResource = compress_target_.Get();
    src_tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_tex.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst_buf {};
    dst_buf.pResource = copy_buffer_.Get();
    dst_buf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_buf.PlacedFootprint.Offset = 0;
    dst_buf.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    dst_buf.PlacedFootprint.Footprint.Width = static_cast<UINT>(block_width_);
    dst_buf.PlacedFootprint.Footprint.Height = static_cast<UINT>(block_height_);
    dst_buf.PlacedFootprint.Footprint.Depth = 1;
    dst_buf.PlacedFootprint.Footprint.RowPitch = copy_row_pitch_;
    command_list_->CopyTextureRegion(&dst_buf, 0, 0, 0, &src_tex, nullptr);

    D3D12_RESOURCE_BARRIER buf_barrier = Transition(copy_buffer_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    command_list_->ResourceBarrier(1, &buf_barrier);

    D3D12_TEXTURE_COPY_LOCATION bc6_src {};
    bc6_src.pResource = copy_buffer_.Get();
    bc6_src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    bc6_src.PlacedFootprint.Offset = 0;
    bc6_src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_BC6H_UF16;
    bc6_src.PlacedFootprint.Footprint.Width = static_cast<UINT>(width_);
    bc6_src.PlacedFootprint.Footprint.Height = static_cast<UINT>(height_);
    bc6_src.PlacedFootprint.Footprint.Depth = 1;
    bc6_src.PlacedFootprint.Footprint.RowPitch = copy_row_pitch_;
    D3D12_TEXTURE_COPY_LOCATION bc6_dst {};
    bc6_dst.pResource = slots_[slot_index].texture.Get();
    bc6_dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    bc6_dst.SubresourceIndex = 0;
    command_list_->CopyTextureRegion(&bc6_dst, 0, 0, 0, &bc6_src, nullptr);
    if (out_bc6_payload)
    {
        if (!readback_buffer_)
        {
            error = L"BC6U readback buffer is not initialized.";
            return false;
        }
        command_list_->CopyBufferRegion(readback_buffer_.Get(), 0, copy_buffer_.Get(), 0, copy_buffer_size_);
    }

    D3D12_RESOURCE_BARRIER post[] {
        Transition(source_texture_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
        Transition(compress_target_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
        Transition(copy_buffer_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
        Transition(slots_[slot_index].texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)
    };
    command_list_->ResourceBarrier(static_cast<UINT>(sizeof(post) / sizeof(post[0])), post);

    mark = std::chrono::high_resolution_clock::now();
    if (!ExecuteAndWait(error))
        return false;
    last_gpu_wait_ms_ = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - mark).count();
    last_bc6_dispatch_ms_ = last_gpu_wait_ms_;
    if (out_bc6_payload)
    {
        out_bc6_payload->resize(static_cast<size_t>(copy_buffer_size_));
        void* mapped = nullptr;
        D3D12_RANGE read_range { 0, static_cast<SIZE_T>(copy_buffer_size_) };
        hr = readback_buffer_->Map(0, &read_range, &mapped);
        if (FAILED(hr) || !mapped)
        {
            error = HresultMessage(L"Map(BC6H readback buffer)", hr);
            out_bc6_payload->clear();
            return false;
        }
        std::memcpy(out_bc6_payload->data(), mapped, static_cast<size_t>(copy_buffer_size_));
        D3D12_RANGE written_range { 0, 0 };
        readback_buffer_->Unmap(0, &written_range);
    }

    Slot& slot = slots_[slot_index];
    slot.info.frame_index = frame_index;
    slot.info.ready = true;
    slot.info.upload_serial = ++upload_count_;
    last_upload_ms_ = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - started).count();
    return true;
}

bool D3D12SharedTextureRing::UploadBc6PayloadToSlot(
    size_t slot_index,
    int frame_index,
    const std::vector<uint8_t>& bc6_payload,
    std::wstring& error)
{
    if (output_format_ != OutputFormat::Bc6u)
    {
        error = L"BC6U payload promotion requested for non-BC6U output.";
        return false;
    }
    if (slot_index >= slots_.size())
    {
        error = L"D3D12 shared texture slot out of range.";
        return false;
    }
    if (!upload_buffer_ || bc6_payload.size() != static_cast<size_t>(copy_buffer_size_))
    {
        error = L"BC6U payload size does not match the D3D12 upload footprint.";
        return false;
    }

    const auto started = std::chrono::high_resolution_clock::now();
    if (!EnsureSlotCreated(slot_index, error))
        return false;

    void* mapped = nullptr;
    D3D12_RANGE read_range { 0, 0 };
    HRESULT hr = upload_buffer_->Map(0, &read_range, &mapped);
    if (FAILED(hr) || !mapped)
    {
        error = HresultMessage(L"Map(BC6H payload upload buffer)", hr);
        return false;
    }
    std::memcpy(mapped, bc6_payload.data(), bc6_payload.size());
    D3D12_RANGE written_range { 0, static_cast<SIZE_T>(bc6_payload.size()) };
    upload_buffer_->Unmap(0, &written_range);

    hr = allocator_->Reset();
    if (FAILED(hr))
    {
        error = HresultMessage(L"CommandAllocator Reset(BC6H payload)", hr);
        return false;
    }
    hr = command_list_->Reset(allocator_.Get(), nullptr);
    if (FAILED(hr))
    {
        error = HresultMessage(L"CommandList Reset(BC6H payload)", hr);
        return false;
    }

    D3D12_RESOURCE_BARRIER pre = Transition(slots_[slot_index].texture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    command_list_->ResourceBarrier(1, &pre);

    D3D12_TEXTURE_COPY_LOCATION src {};
    src.pResource = upload_buffer_.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = 0;
    src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_BC6H_UF16;
    src.PlacedFootprint.Footprint.Width = static_cast<UINT>(width_);
    src.PlacedFootprint.Footprint.Height = static_cast<UINT>(height_);
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = copy_row_pitch_;
    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = slots_[slot_index].texture.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    command_list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    D3D12_RESOURCE_BARRIER post = Transition(slots_[slot_index].texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    command_list_->ResourceBarrier(1, &post);

    const auto mark = std::chrono::high_resolution_clock::now();
    if (!ExecuteAndWait(error))
        return false;
    last_reconstruct_ms_ = 0.0;
    last_cuda_copy_ms_ = 0.0;
    last_bc6_dispatch_ms_ = 0.0;
    last_gpu_wait_ms_ = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - mark).count();

    Slot& slot = slots_[slot_index];
    slot.info.frame_index = frame_index;
    slot.info.ready = true;
    slot.info.upload_serial = ++upload_count_;
    last_upload_ms_ = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - started).count();
    return true;
}

bool D3D12SharedTextureRing::EncodePreparedCudaToBc6Payload(
    const CudaDwabPreparedFrame& frame,
    std::vector<uint8_t>& out_bc6_payload,
    std::wstring& error)
{
    if (output_format_ != OutputFormat::Bc6u)
    {
        error = L"BC6U RAM encoder requested for non-BC6U output.";
        return false;
    }
    if (slots_.empty())
    {
        error = L"BC6U RAM encoder has no staging slot.";
        return false;
    }
    return UploadPreparedCudaToSlot(0, -1, frame, &out_bc6_payload, error);
}
