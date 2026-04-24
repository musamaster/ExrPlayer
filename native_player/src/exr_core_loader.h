#pragma once

#include "exr_loader.h"

#include <filesystem>
#include <string>

bool LoadExrFrameCore(
    const std::filesystem::path& path,
    float exposure,
    bool prefer_cuda,
    bool generate_preview_bgra,
    DecodedFrame& out_frame,
    std::wstring& error);
