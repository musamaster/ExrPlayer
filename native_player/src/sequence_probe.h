#pragma once

#include <filesystem>
#include <string>
#include <vector>

struct SequenceFrameInfo
{
    std::filesystem::path path;
    int width = 0;
    int height = 0;
    std::wstring compression;
    std::vector<std::wstring> channels;
};

struct SequenceProbeResult
{
    std::vector<std::filesystem::path> files;
    SequenceFrameInfo first_frame;
    std::wstring selected_stem;
    size_t ignored_files = 0;
    bool is_dwab = false;
};

bool ProbeSequenceFolder(
    const std::filesystem::path& folder,
    SequenceProbeResult& result,
    std::wstring& error);
