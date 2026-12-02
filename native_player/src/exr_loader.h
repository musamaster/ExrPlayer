#pragma once

#include <exr_decoder/decoded_frame.h>

#include <filesystem>
#include <string>

bool LoadExrFrame(
    const std::filesystem::path& path,
    float exposure,
    bool prefer_cuda,
    bool generate_preview_bgra,
    DecodedFrame& out_frame,
    std::wstring& error);
