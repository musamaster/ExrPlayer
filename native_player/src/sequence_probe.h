#pragma once

#include <filesystem>
#include <cstdint>
#include <string>
#include <vector>

struct SequenceFrameInfo
{
    std::filesystem::path path;
    int width = 0;
    int height = 0;
    int display_width = 0;
    int display_height = 0;
    std::wstring compression;
    std::vector<std::wstring> channels;
    uint64_t payload_offset = 0;
    uint64_t payload_bytes = 0;
    uint32_t dxgi_format = 0;
};

struct SequenceProbeResult
{
    std::vector<std::filesystem::path> files;
    SequenceFrameInfo first_frame;
    std::wstring selected_stem;
    size_t ignored_files = 0;
    bool is_dwab = false;
    bool is_dds_bc6u = false;
};

bool ProbeSequenceFolder(
    const std::filesystem::path& folder,
    SequenceProbeResult& result,
    std::wstring& error);
