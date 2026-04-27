#pragma once

#include "exr_loader.h"

#include <filesystem>
#include <string>

bool LoadDwabFrameCuda(
    const std::filesystem::path& path,
    DecodedFrame& out_frame,
    std::wstring& error);
