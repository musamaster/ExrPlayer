#include "sequence_probe.h"

#include <Imath/ImathBox.h>
#include <OpenEXR/ImfCompression.h>
#include <OpenEXR/ImfChannelList.h>
#include <OpenEXR/ImfHeader.h>
#include <OpenEXR/ImfInputFile.h>

#include <algorithm>
#include <cwctype>
#include <cstring>
#include <map>

using namespace OPENEXR_IMF_NAMESPACE;

namespace
{
std::wstring CompressionToString(Compression c)
{
    switch (c)
    {
    case NO_COMPRESSION: return L"NONE";
    case RLE_COMPRESSION: return L"RLE";
    case ZIPS_COMPRESSION: return L"ZIPS";
    case ZIP_COMPRESSION: return L"ZIP";
    case PIZ_COMPRESSION: return L"PIZ";
    case PXR24_COMPRESSION: return L"PXR24";
    case B44_COMPRESSION: return L"B44";
    case B44A_COMPRESSION: return L"B44A";
    case DWAA_COMPRESSION: return L"DWAA";
    case DWAB_COMPRESSION: return L"DWAB";
    case HTJ2K256_COMPRESSION: return L"HTJ2K256";
    case HTJ2K32_COMPRESSION: return L"HTJ2K32";
    default: return L"UNKNOWN";
    }
}

bool IsDigitsOnly(const std::wstring& text)
{
    if (text.empty())
        return false;
    return std::all_of(text.begin(), text.end(), [](wchar_t ch) {
        return std::iswdigit(ch) != 0;
    });
}

std::wstring SequenceStemKey(const std::filesystem::path& path)
{
    const std::wstring stem = path.stem().wstring();
    const size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos && IsDigitsOnly(stem.substr(dot + 1)))
        return stem.substr(0, dot);
    return stem;
}
}

bool ProbeSequenceFolder(
    const std::filesystem::path& folder,
    SequenceProbeResult& result,
    std::wstring& error)
{
    error.clear();
    result = {};

    try
    {
        std::map<std::wstring, std::vector<std::filesystem::path>> groups;
        for (const auto& entry : std::filesystem::directory_iterator(folder))
        {
            if (!entry.is_regular_file()) continue;
            const auto ext = entry.path().extension().wstring();
            if (ext == L".exr" || ext == L".EXR")
                groups[SequenceStemKey(entry.path())].push_back(entry.path());
        }

        if (groups.empty())
        {
            error = L"No EXR files found in the folder.";
            return false;
        }

        auto best = groups.begin();
        for (auto it = groups.begin(); it != groups.end(); ++it)
        {
            std::sort(it->second.begin(), it->second.end());
            if (it->second.size() > best->second.size())
                best = it;
        }

        result.selected_stem = best->first;
        result.files = best->second;
        size_t total_files = 0;
        for (const auto& group : groups)
            total_files += group.second.size();
        result.ignored_files = total_files - result.files.size();

        result.first_frame.path = result.files.front();
        InputFile file(result.first_frame.path.string().c_str());
        const Header& header = file.header();
        const IMATH_NAMESPACE::Box2i dw = header.dataWindow();
        result.first_frame.width = dw.max.x - dw.min.x + 1;
        result.first_frame.height = dw.max.y - dw.min.y + 1;
        result.first_frame.compression = CompressionToString(header.compression());
        result.is_dwab = (header.compression() == DWAB_COMPRESSION);

        for (ChannelList::ConstIterator it = header.channels().begin(); it != header.channels().end(); ++it)
        {
            result.first_frame.channels.emplace_back(
                it.name(),
                it.name() + std::strlen(it.name()));
        }

        return true;
    }
    catch (const std::exception& ex)
    {
        error = std::wstring(ex.what(), ex.what() + std::strlen(ex.what()));
        return false;
    }
}
