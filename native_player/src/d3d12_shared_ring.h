#pragma once

#include "cuda_dwab_decoder.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdint>
#include <string>
#include <vector>

struct CudaD3D12TextureInterop;

class D3D12SharedTextureRing
{
public:
    struct SlotInfo
    {
        std::wstring shared_name;
        uint64_t upload_serial = 0;
        int frame_index = -1;
        bool ready = false;
    };

    bool Initialize(
        int width,
        int height,
        size_t slot_count,
        const std::wstring& stream_name,
        std::wstring& error);
    void Shutdown();

    bool UploadPreparedCudaToSlot(
        size_t slot_index,
        int frame_index,
        const CudaDwabPreparedFrame& frame,
        std::wstring& error);

    size_t SlotCount() const { return slots_.size(); }
    const SlotInfo& GetSlotInfo(size_t slot_index) const { return slots_[slot_index].info; }
    uint64_t UploadCount() const { return upload_count_; }
    double LastUploadMs() const { return last_upload_ms_; }

private:
    struct Slot
    {
        SlotInfo info;
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        HANDLE shared_handle = nullptr;
        uint64_t allocation_size = 0;
        CudaD3D12TextureInterop* cuda_interop = nullptr;
    };

    bool CreateDevice(std::wstring& error);
    bool CreateSlot(size_t slot_index, Slot& slot, const std::wstring& stream_name, std::wstring& error);
    bool EnsureSlotCreated(size_t slot_index, std::wstring& error);

    int width_ = 0;
    int height_ = 0;
    std::wstring stream_name_;
    uint64_t upload_count_ = 0;
    double last_upload_ms_ = 0.0;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    std::vector<Slot> slots_;
};
