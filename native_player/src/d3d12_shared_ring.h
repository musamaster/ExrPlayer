#pragma once

#include <exr_decoder/cuda_dwab_decoder.h>

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#if EXR_PLAYER_HAS_DIRECTSTORAGE
#include <dstorage.h>
#endif

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

struct CudaD3D12TextureInterop;

class D3D12SharedTextureRing
{
public:
    enum class OutputFormat
    {
        Rgba16Float,
        Bc6u
    };

    struct SlotInfo
    {
        std::wstring shared_name;
        uint64_t upload_serial = 0;
        int frame_index = -1;
        bool ready = false;
    };

    struct DdsFileUpload
    {
        size_t slot_index = 0;
        int frame_index = -1;
        std::filesystem::path path;
    };

    bool Initialize(
        int width,
        int height,
        size_t slot_count,
        const std::wstring& stream_name,
        OutputFormat output_format,
        int bc6_quality,
        std::wstring& error);
    void Shutdown();

    bool UploadPreparedCudaToSlot(
        size_t slot_index,
        int frame_index,
        const CudaDwabPreparedFrame& frame,
        std::vector<uint8_t>* out_bc6_payload,
        std::wstring& error);
    bool UploadPreparedCudaToSlot(
        size_t slot_index,
        int frame_index,
        const CudaDwabPreparedFrame& frame,
        std::wstring& error)
    {
        return UploadPreparedCudaToSlot(slot_index, frame_index, frame, nullptr, error);
    }

    bool UploadBc6PayloadToSlot(
        size_t slot_index,
        int frame_index,
        const std::vector<uint8_t>& bc6_payload,
        std::wstring& error);
    bool UploadBc6PayloadToSlot(
        size_t slot_index,
        int frame_index,
        const std::function<bool(void* dst, size_t byte_count, std::wstring& error)>& fill_upload_buffer,
        std::wstring& error);
    bool UploadBc6DdsFileToSlot(
        size_t slot_index,
        int frame_index,
        const std::filesystem::path& path,
        uint64_t payload_offset,
        uint64_t payload_bytes,
        std::wstring& error);
    bool UploadBc6DdsFilesToSlots(
        const std::vector<DdsFileUpload>& uploads,
        uint64_t payload_offset,
        uint64_t payload_bytes,
        std::wstring& error);
    bool PrimeDirectStorage(std::wstring& error);
    bool EncodePreparedCudaToBc6Payload(
        const CudaDwabPreparedFrame& frame,
        std::vector<uint8_t>& out_bc6_payload,
        std::wstring& error);

    size_t SlotCount() const { return slots_.size(); }
    const SlotInfo& GetSlotInfo(size_t slot_index) const { return slots_[slot_index].info; }
    uint64_t UploadCount() const { return upload_count_; }
    uint64_t Bc6PayloadBytes() const { return output_format_ == OutputFormat::Bc6u ? copy_buffer_size_ : 0; }
    double LastUploadMs() const { return last_upload_ms_; }
    double LastReconstructMs() const { return last_reconstruct_ms_; }
    double LastCudaCopyMs() const { return last_cuda_copy_ms_; }
    double LastBc6DispatchMs() const { return last_bc6_dispatch_ms_; }
    double LastGpuWaitMs() const { return last_gpu_wait_ms_; }
    double LastDdsSlotCreateMs() const { return last_dds_slot_create_ms_; }
    double LastDdsSetupMs() const { return last_dds_setup_ms_; }
    double LastDStorageOpenMs() const { return last_dstorage_open_ms_; }
    double LastDStorageSubmitMs() const { return last_dstorage_submit_ms_; }
    double LastDStorageWaitMs() const { return last_dstorage_wait_ms_; }
    double LastDdsRepackEncodeMs() const { return last_dds_repack_encode_ms_; }
    double LastDdsExecuteWaitMs() const { return last_dds_execute_wait_ms_; }
    bool LastDdsDirectTextureUpload() const { return last_dds_direct_texture_upload_; }
    OutputFormat Format() const { return output_format_; }
    int Bc6Quality() const { return bc6_quality_; }
    DXGI_FORMAT DxgiFormat() const;
    bool OpenSharedFenceByName(const std::wstring& name, Microsoft::WRL::ComPtr<ID3D12Fence>& out_fence, std::wstring& error);

private:
    struct Slot
    {
        SlotInfo info;
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        HANDLE shared_handle = nullptr;
        uint64_t allocation_size = 0;
    };

    bool CreateDevice(std::wstring& error);
    bool CreateUploadResources(std::wstring& error);
    bool CreateSlot(size_t slot_index, Slot& slot, const std::wstring& stream_name, std::wstring& error);
    bool EnsureSlotCreated(size_t slot_index, std::wstring& error);
    bool CompileCompressor(std::wstring& error);
    bool ExecuteAndWait(std::wstring& error);
    bool EnsureDirectStorage(std::wstring& error);
    bool EnsureDdsRepackResources(uint64_t tight_payload_bytes, std::wstring& error);
    bool EnsureDdsBatchTightBuffers(size_t count, uint64_t tight_payload_bytes, std::wstring& error);

    int width_ = 0;
    int height_ = 0;
    int block_width_ = 0;
    int block_height_ = 0;
    OutputFormat output_format_ = OutputFormat::Bc6u;
    int bc6_quality_ = 1;
    std::wstring stream_name_;
    uint64_t upload_count_ = 0;
    double last_upload_ms_ = 0.0;
    double last_reconstruct_ms_ = 0.0;
    double last_cuda_copy_ms_ = 0.0;
    double last_bc6_dispatch_ms_ = 0.0;
    double last_gpu_wait_ms_ = 0.0;
    double last_dds_slot_create_ms_ = 0.0;
    double last_dds_setup_ms_ = 0.0;
    double last_dstorage_open_ms_ = 0.0;
    double last_dstorage_submit_ms_ = 0.0;
    double last_dstorage_wait_ms_ = 0.0;
    double last_dds_repack_encode_ms_ = 0.0;
    double last_dds_execute_wait_ms_ = 0.0;
    bool last_dds_direct_texture_upload_ = false;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list_;
    D3D12_COMMAND_LIST_TYPE command_list_type_ = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    HANDLE fence_event_ = nullptr;
    uint64_t fence_value_ = 0;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_signature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_state_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descriptor_heap_;
    UINT descriptor_stride_ = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> source_texture_;
    Microsoft::WRL::ComPtr<ID3D12Resource> compress_target_;
    Microsoft::WRL::ComPtr<ID3D12Resource> copy_buffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback_buffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> upload_buffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> dstorage_tight_buffer_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> dstorage_batch_tight_buffers_;
    Microsoft::WRL::ComPtr<ID3D12Resource> dstorage_padded_buffer_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> dds_repack_root_signature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> dds_repack_pipeline_state_;
    uint32_t copy_row_pitch_ = 0;
    uint64_t copy_buffer_size_ = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> constant_buffer_;
    uint8_t* mapped_constants_ = nullptr;
    HANDLE source_shared_handle_ = nullptr;
    uint64_t source_allocation_size_ = 0;
    CudaD3D12TextureInterop* source_cuda_interop_ = nullptr;
#if EXR_PLAYER_HAS_DIRECTSTORAGE
    Microsoft::WRL::ComPtr<IDStorageFactory> dstorage_factory_;
    Microsoft::WRL::ComPtr<IDStorageQueue> dstorage_queue_;
    Microsoft::WRL::ComPtr<IDStorageStatusArray> dstorage_status_;
    Microsoft::WRL::ComPtr<ID3D12Fence> dstorage_fence_;
    HANDLE dstorage_fence_event_ = nullptr;
    uint64_t dstorage_fence_value_ = 0;
#endif
    std::vector<Slot> slots_;
};
