#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct DecodedFrame
{
    int width = 0;
    int height = 0;
    double decode_ms = 0.0;
    std::wstring decoder_name;
    std::vector<uint16_t> rgba_half;
    std::vector<uint8_t> preview_bgra;
};

bool LoadExrFrame(
    const std::filesystem::path& path,
    float exposure,
    bool prefer_cuda,
    bool generate_preview_bgra,
    DecodedFrame& out_frame,
    std::wstring& error);
