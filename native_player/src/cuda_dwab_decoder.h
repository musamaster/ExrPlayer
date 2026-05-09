#pragma once

#include "exr_loader.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

struct ID3D11Texture2D;

struct CudaDwabPreparedFrame
{
    CudaDwabPreparedFrame() = default;
    ~CudaDwabPreparedFrame();
    CudaDwabPreparedFrame(const CudaDwabPreparedFrame&) = delete;
    CudaDwabPreparedFrame& operator=(const CudaDwabPreparedFrame&) = delete;
    CudaDwabPreparedFrame(CudaDwabPreparedFrame&& other) noexcept;
    CudaDwabPreparedFrame& operator=(CudaDwabPreparedFrame&& other) noexcept;

    int width = 0;
    int height = 0;
    int scanlines_per_chunk = 0;
    int total_blocks_x = 0;
    int total_blocks_y = 0;
    double prepare_ms = 0.0;
    double read_ms = 0.0;
    double cpu_decode_ms = 0.0;
    double ac_huffman_ms = 0.0;
    double dc_decode_ms = 0.0;
    double ac_meta_ms = 0.0;
    double max_chunk_ac_ms = 0.0;
    double max_chunk_dc_ms = 0.0;
    double max_chunk_meta_ms = 0.0;
    void* pinned_dc = nullptr;
    void* pinned_ac = nullptr;
    size_t pinned_dc_capacity = 0;
    size_t pinned_ac_capacity = 0;
    size_t dc_count = 0;
    size_t ac_count = 0;
    std::vector<uint16_t> dc;
    std::vector<uint16_t> ac;
    std::vector<uint32_t> ac_offsets;
    std::vector<uint32_t> ac_counts;
    std::vector<uint32_t> chunk_dc_bases;
    std::vector<uint32_t> chunk_ac_bases;
    std::vector<uint32_t> chunk_ac_meta_bases;
    std::vector<uint32_t> chunk_plane_blocks;

    uint16_t* DcData() { return pinned_dc ? static_cast<uint16_t*>(pinned_dc) : dc.data(); }
    uint16_t* AcData() { return pinned_ac ? static_cast<uint16_t*>(pinned_ac) : ac.data(); }
    const uint16_t* DcData() const { return pinned_dc ? static_cast<const uint16_t*>(pinned_dc) : dc.data(); }
    const uint16_t* AcData() const { return pinned_ac ? static_cast<const uint16_t*>(pinned_ac) : ac.data(); }
    size_t DcCount() const { return pinned_dc ? dc_count : dc.size(); }
    size_t AcCount() const { return pinned_ac ? ac_count : ac.size(); }
};

bool LoadDwabFrameCuda(
    const std::filesystem::path& path,
    DecodedFrame& out_frame,
    std::wstring& error);

bool PrepareDwabFrameCudaInput(
    const std::filesystem::path& path,
    int chunk_threads,
    CudaDwabPreparedFrame& out_frame,
    std::wstring& error);

bool ReconstructPreparedDwabFrameCuda(
    const CudaDwabPreparedFrame& prepared,
    bool gpu_only,
    DecodedFrame& out_frame,
    std::wstring& error);

bool ReconstructPreparedDwabFrameCudaInto(
    const CudaDwabPreparedFrame& prepared,
    uint16_t* out_rgba_half,
    size_t out_rgba_half_count,
    int& out_width,
    int& out_height,
    double& out_decode_ms,
    std::wstring& error);

bool ReconstructPreparedDwabFrameCudaDevice(
    const CudaDwabPreparedFrame& prepared,
    const void*& device_rgba_half,
    int& width,
    int& height,
    std::wstring& error);

bool ReconstructPreparedDwabFrameToD3D11Texture(
    const CudaDwabPreparedFrame& prepared,
    ID3D11Texture2D* texture,
    std::wstring& error);
