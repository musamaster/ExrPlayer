#pragma once

#include "exr_loader.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d11.h>

#include <cstdint>
#include <functional>
#include <shared_mutex>
#include <mutex>
#include <string>
#include <vector>

struct CudaDwabPreparedFrame;

class D3D11Renderer
{
public:
    enum class DisplayTransform : uint32_t
    {
        Linear = 0,
        Aces13Srgb = 1,
        Aces20Srgb = 2
    };

    struct RenderStats
    {
        double last_render_ms = 0.0;
        double avg_render_ms = 0.0;
        double max_render_ms = 0.0;
        uint64_t render_count = 0;
    };

    bool Initialize(HWND hwnd, std::wstring& error);
    void Shutdown();
    void Resize(uint32_t width, uint32_t height);
    void ConfigureFrameCapacity(int frame_width, int frame_height, size_t total_frames, size_t capacity_hint = 0);
    size_t FrameCapacity() const;
    bool IsSlotReady(size_t slot_index) const;
    bool UploadToSlot(size_t slot_index, size_t frame_index, const DecodedFrame& frame, std::wstring& error);
    bool TryUploadToSlot(size_t slot_index, size_t frame_index, const DecodedFrame& frame, std::wstring& error);
    bool UploadPreparedCudaToSlot(
        size_t slot_index,
        size_t frame_index,
        const CudaDwabPreparedFrame& frame,
        std::wstring& error,
        const std::function<void()>& before_copy = {});
    void RenderSlot(size_t slot_index);
    size_t ResidentFrameCount() const;
    bool HasFrame(size_t frame_index) const;
    bool TouchFrame(size_t frame_index);
    bool UploadFrame(size_t frame_index, const DecodedFrame& frame, std::wstring& error);
    void Render(size_t frame_index);
    RenderStats GetRenderStats() const;
    void SetDisplayTransform(DisplayTransform transform);
    DisplayTransform GetDisplayTransform() const;
    static const wchar_t* DisplayTransformName(DisplayTransform transform);

private:
    struct TextureSlot
    {
        size_t frame_index = static_cast<size_t>(-1);
        uint64_t last_used = 0;
        int width = 0;
        int height = 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    };

    bool CreateDeviceAndSwapChain(HWND hwnd, std::wstring& error);
    bool CreatePipeline(std::wstring& error);
    void CreateRenderTarget();
    void UpdateAspectConstants(int texture_width, int texture_height);
    size_t EstimateFrameCapacity(int frame_width, int frame_height, size_t total_frames) const;
    int FindSlotIndex(size_t frame_index) const;
    int AcquireSlotIndex(int width, int height);
    bool EnsureSlotTexture(TextureSlot& slot, int width, int height, std::wstring& error);
    bool UploadToSlotInternal(size_t slot_index, size_t frame_index, const DecodedFrame& frame, bool wait_for_render, std::wstring& error);

    HWND hwnd_ = nullptr;
    uint32_t backbuffer_width_ = 1;
    uint32_t backbuffer_height_ = 1;
    uint64_t use_counter_ = 0;
    bool cuda_interop_checked_ = false;
    bool cuda_interop_available_ = false;
    DisplayTransform display_transform_ = DisplayTransform::Linear;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain> swap_chain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> aces13_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> aces20_pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constant_buffer_;

    mutable std::shared_mutex cache_mutex_;
    mutable std::mutex render_mutex_;
    std::vector<TextureSlot> slots_;
    std::vector<int> frame_to_slot_;
    RenderStats render_stats_ {};
};
