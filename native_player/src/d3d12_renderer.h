#pragma once

#include "exr_loader.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

class D3D12Renderer
{
public:
    struct RenderStats
    {
        double last_render_ms = 0.0;
        double avg_render_ms = 0.0;
        double max_render_ms = 0.0;
        uint64_t render_count = 0;
    };

    bool Initialize(HWND hwnd, std::wstring& error);
    void Resize(uint32_t width, uint32_t height);
    void ConfigureFrameCapacity(int frame_width, int frame_height, size_t total_frames, size_t capacity_hint = 0);
    size_t FrameCapacity() const;
    size_t ResidentFrameCount() const;
    bool HasFrame(size_t frame_index) const;
    bool TouchFrame(size_t frame_index);
    bool UploadFrame(size_t frame_index, const DecodedFrame& frame, std::wstring& error);
    void Render(size_t frame_index);
    RenderStats GetRenderStats() const;

private:
    static constexpr UINT kBackBufferCount = 2;

    struct TextureSlot
    {
        size_t frame_index = static_cast<size_t>(-1);
        uint64_t last_used = 0;
        int width = 0;
        int height = 0;
        UINT srv_index = 0;
        uint64_t ready_fence = 0;
        bool resident = false;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        Microsoft::WRL::ComPtr<ID3D12Resource> upload;
    };

    struct FrameContext
    {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        uint64_t fence_value = 0;
    };

    bool CreateDevice(std::wstring& error);
    bool CreateQueues(std::wstring& error);
    bool CreateSwapChain(std::wstring& error);
    bool CreateDescriptors(std::wstring& error);
    bool CreatePipeline(std::wstring& error);
    bool CreateFrameContexts(std::wstring& error);
    void CreateRenderTargets();
    void WaitForFrame(UINT frame_index);
    void FlushGraphics();
    void FlushCopy();
    UINT CurrentBackBufferIndex() const;
    void UpdateAspectConstants(int texture_width, int texture_height, UINT srv_index);
    size_t EstimateFrameCapacity(int frame_width, int frame_height, size_t total_frames) const;
    int FindSlotIndex(size_t frame_index) const;
    int AcquireSlotIndex(int width, int height);
    D3D12_CPU_DESCRIPTOR_HANDLE RtvHandle(UINT index) const;
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpuHandle(UINT index) const;
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpuHandle(UINT index) const;

    HWND hwnd_ = nullptr;
    uint32_t backbuffer_width_ = 1;
    uint32_t backbuffer_height_ = 1;
    int frame_width_ = 0;
    int frame_height_ = 0;
    uint64_t use_counter_ = 0;
    UINT rtv_descriptor_size_ = 0;
    UINT cbv_srv_uav_descriptor_size_ = 0;
    uint64_t graphics_fence_value_ = 0;
    uint64_t copy_fence_value_ = 0;

    Microsoft::WRL::ComPtr<IDXGIFactory4> factory_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> graphics_queue_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> copy_queue_;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swap_chain_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv_heap_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_signature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_state_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> graphics_list_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> copy_list_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> copy_allocator_;
    Microsoft::WRL::ComPtr<ID3D12Fence> graphics_fence_;
    Microsoft::WRL::ComPtr<ID3D12Fence> copy_fence_;
    Microsoft::WRL::ComPtr<ID3D12Resource> constant_buffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> backbuffers_[kBackBufferCount];
    FrameContext frame_contexts_[kBackBufferCount];
    HANDLE graphics_fence_event_ = nullptr;
    HANDLE copy_fence_event_ = nullptr;

    mutable std::shared_mutex cache_mutex_;
    mutable std::mutex graphics_mutex_;
    mutable std::mutex copy_mutex_;
    std::vector<TextureSlot> slots_;
    std::vector<int> frame_to_slot_;
    RenderStats render_stats_ {};
};
