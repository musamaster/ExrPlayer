#include "d3d12_shared_ring.h"
#include "cuda_tonemap.h"

#include <algorithm>
#include <chrono>
#include <sstream>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

namespace
{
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
}

bool D3D12SharedTextureRing::Initialize(
    int width,
    int height,
    size_t slot_count,
    const std::wstring& stream_name,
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
    stream_name_ = stream_name;
    if (!CreateDevice(error))
        return false;

    slots_.resize(slot_count);
    for (size_t i = 0; i < slots_.size(); ++i)
    {
        // Publish deterministic names immediately. The expensive D3D12 resource
        // and CUDA external-memory import are created lazily on first upload.
        slots_[i].info.shared_name = L"Local\\DwabTexture_" + LeafStreamName(stream_name_) + L"_" + std::to_wstring(i);
    }
    return true;
}

void D3D12SharedTextureRing::Shutdown()
{
    for (Slot& slot : slots_)
    {
        if (slot.cuda_interop)
        {
            CudaDestroyD3D12TextureInterop(slot.cuda_interop);
            slot.cuda_interop = nullptr;
        }
        if (slot.shared_handle)
        {
            CloseHandle(slot.shared_handle);
            slot.shared_handle = nullptr;
        }
        slot.texture.Reset();
        slot.info = {};
    }
    slots_.clear();
    device_.Reset();
    width_ = 0;
    height_ = 0;
    stream_name_.clear();
    upload_count_ = 0;
    last_upload_ms_ = 0.0;
}

bool D3D12SharedTextureRing::CreateDevice(std::wstring& error)
{
    Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateDXGIFactory1", hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> chosen;
    for (UINT index = 0;; ++index)
    {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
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
    return true;
}

bool D3D12SharedTextureRing::CreateSlot(size_t slot_index, Slot& slot, const std::wstring& stream_name, std::wstring& error)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = static_cast<UINT64>(width_);
    desc.Height = static_cast<UINT>(height_);
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    HRESULT hr = device_->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_SHARED,
        &desc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(slot.texture.GetAddressOf()));
    if (FAILED(hr))
    {
        error = HresultMessage(L"CreateCommittedResource(shared texture)", hr);
        return false;
    }

    const D3D12_RESOURCE_ALLOCATION_INFO allocation = device_->GetResourceAllocationInfo(0, 1, &desc);
    slot.allocation_size = allocation.SizeInBytes;
    if (slot.info.shared_name.empty())
        slot.info.shared_name = L"Local\\DwabTexture_" + LeafStreamName(stream_name) + L"_" + std::to_wstring(slot_index);

    SECURITY_DESCRIPTOR sd {};
    SECURITY_ATTRIBUTES sa = MakeSharedSecurityAttributes(sd);
    hr = device_->CreateSharedHandle(
        slot.texture.Get(),
        &sa,
        GENERIC_ALL,
        slot.info.shared_name.c_str(),
        &slot.shared_handle);
    if (FAILED(hr) || !slot.shared_handle)
    {
        error = HresultMessage(L"CreateSharedHandle(texture)", hr);
        return false;
    }

    return CudaCreateD3D12TextureInterop(
        slot.shared_handle,
        slot.allocation_size,
        width_,
        height_,
        slot.cuda_interop,
        error);
}

bool D3D12SharedTextureRing::EnsureSlotCreated(size_t slot_index, std::wstring& error)
{
    if (slot_index >= slots_.size())
    {
        error = L"D3D12 shared texture slot out of range.";
        return false;
    }
    Slot& slot = slots_[slot_index];
    if (slot.texture && slot.cuda_interop)
        return true;
    return CreateSlot(slot_index, slot, stream_name_, error);
}

bool D3D12SharedTextureRing::UploadPreparedCudaToSlot(
    size_t slot_index,
    int frame_index,
    const CudaDwabPreparedFrame& frame,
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

    const auto started = std::chrono::high_resolution_clock::now();
    const void* device_rgba_half = nullptr;
    int device_width = 0;
    int device_height = 0;
    if (!ReconstructPreparedDwabFrameCudaDevice(frame, device_rgba_half, device_width, device_height, error))
        return false;

    if (!EnsureSlotCreated(slot_index, error))
        return false;

    Slot& slot = slots_[slot_index];
    if (!CudaCopyRGBAHalfDeviceToD3D12Texture(slot.cuda_interop, device_rgba_half, device_width, device_height, error))
        return false;

    slot.info.frame_index = frame_index;
    slot.info.ready = true;
    slot.info.upload_serial = ++upload_count_;
    last_upload_ms_ = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - started).count();
    return true;
}
