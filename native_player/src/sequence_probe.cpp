#include "sequence_probe.h"

#include <Imath/ImathBox.h>
#include <OpenEXR/ImfCompression.h>
#include <OpenEXR/ImfChannelList.h>
#include <OpenEXR/ImfHeader.h>
#include <OpenEXR/ImfInputFile.h>

#include <algorithm>
#include <cwctype>
#include <cstring>
#include <fstream>
#include <map>

using namespace OPENEXR_IMF_NAMESPACE;

namespace
{
constexpr uint32_t MakeFourCc(char a, char b, char c, char d)
{
    return static_cast<uint32_t>(static_cast<unsigned char>(a)) |
        (static_cast<uint32_t>(static_cast<unsigned char>(b)) << 8) |
        (static_cast<uint32_t>(static_cast<unsigned char>(c)) << 16) |
        (static_cast<uint32_t>(static_cast<unsigned char>(d)) << 24);
}

constexpr uint32_t kDdsMagic = MakeFourCc('D', 'D', 'S', ' ');
constexpr uint32_t kDdsFourCcDx10 = MakeFourCc('D', 'X', '1', '0');
constexpr uint32_t kDdsConditionedMagic = MakeFourCc('D', 'W', 'P', '1');
constexpr uint32_t kDxgiFormatBc6hUf16 = 95;
constexpr uint32_t kD3D10ResourceDimensionTexture2D = 3;

#pragma pack(push, 1)
struct DdsPixelFormat
{
    uint32_t size = 0;
    uint32_t flags = 0;
    uint32_t four_cc = 0;
    uint32_t rgb_bit_count = 0;
    uint32_t r_bit_mask = 0;
    uint32_t g_bit_mask = 0;
    uint32_t b_bit_mask = 0;
    uint32_t a_bit_mask = 0;
};

struct DdsHeader
{
    uint32_t size = 0;
    uint32_t flags = 0;
    uint32_t height = 0;
    uint32_t width = 0;
    uint32_t pitch_or_linear_size = 0;
    uint32_t depth = 0;
    uint32_t mip_map_count = 0;
    uint32_t reserved1[11] {};
    DdsPixelFormat pixel_format;
    uint32_t caps = 0;
    uint32_t caps2 = 0;
    uint32_t caps3 = 0;
    uint32_t caps4 = 0;
    uint32_t reserved2 = 0;
};

struct DdsHeaderDx10
{
    uint32_t dxgi_format = 0;
    uint32_t resource_dimension = 0;
    uint32_t misc_flag = 0;
    uint32_t array_size = 0;
    uint32_t misc_flags2 = 0;
};
#pragma pack(pop)

static_assert(sizeof(DdsHeader) == 124);
static_assert(sizeof(DdsHeaderDx10) == 20);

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

uint64_t Bc6TightPayloadBytes(uint32_t width, uint32_t height)
{
    const uint64_t blocks_wide = (static_cast<uint64_t>(width) + 3ull) / 4ull;
    const uint64_t blocks_high = (static_cast<uint64_t>(height) + 3ull) / 4ull;
    return blocks_wide * blocks_high * 16ull;
}

bool ProbeDdsBc6uFile(const std::filesystem::path& path, SequenceFrameInfo& info, std::wstring& error)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        error = L"Could not open DDS file.";
        return false;
    }

    uint32_t magic = 0;
    DdsHeader header {};
    DdsHeaderDx10 dx10 {};
    input.read(reinterpret_cast<char*>(&magic), sizeof(magic));
    input.read(reinterpret_cast<char*>(&header), sizeof(header));
    if (!input || magic != kDdsMagic || header.size != sizeof(DdsHeader) || header.pixel_format.size != sizeof(DdsPixelFormat))
    {
        error = L"Invalid DDS header.";
        return false;
    }
    if (header.pixel_format.four_cc != kDdsFourCcDx10)
    {
        error = L"DDS file is not a DX10-format DDS.";
        return false;
    }

    input.read(reinterpret_cast<char*>(&dx10), sizeof(dx10));
    if (!input)
    {
        error = L"DDS DX10 header is truncated.";
        return false;
    }
    if (dx10.dxgi_format != kDxgiFormatBc6hUf16)
    {
        error = L"DDS file is not BC6U / DXGI_FORMAT_BC6H_UF16.";
        return false;
    }
    if (dx10.resource_dimension != kD3D10ResourceDimensionTexture2D || dx10.array_size != 1)
    {
        error = L"DDS file is not a single 2D texture.";
        return false;
    }
    if (header.width == 0 || header.height == 0)
    {
        error = L"DDS file has invalid dimensions.";
        return false;
    }

    const uint64_t payload_offset = sizeof(magic) + sizeof(header) + sizeof(dx10);
    const uint64_t payload_bytes = Bc6TightPayloadBytes(header.width, header.height);
    std::error_code ec;
    const uint64_t file_size = static_cast<uint64_t>(std::filesystem::file_size(path, ec));
    if (ec || file_size < payload_offset + payload_bytes)
    {
        error = L"DDS file does not contain a complete BC6U top mip.";
        return false;
    }

    info.path = path;
    info.width = static_cast<int>(header.width);
    info.height = static_cast<int>(header.height);
    info.display_width = info.width;
    info.display_height = info.height;
    if (header.reserved1[0] == kDdsConditionedMagic &&
        header.reserved1[1] > 0 &&
        header.reserved1[1] <= header.width &&
        header.reserved1[2] > 0 &&
        header.reserved1[2] <= header.height)
    {
        info.display_width = static_cast<int>(header.reserved1[1]);
        info.display_height = static_cast<int>(header.reserved1[2]);
    }
    info.compression = L"DDS_BC6U";
    info.channels = { L"BC6U" };
    info.payload_offset = payload_offset;
    info.payload_bytes = payload_bytes;
    info.dxgi_format = dx10.dxgi_format;
    return true;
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
        std::map<std::wstring, std::vector<std::filesystem::path>> exr_groups;
        std::map<std::wstring, std::vector<std::filesystem::path>> dds_groups;
        for (const auto& entry : std::filesystem::directory_iterator(folder))
        {
            if (!entry.is_regular_file()) continue;
            const auto ext = entry.path().extension().wstring();
            if (ext == L".exr" || ext == L".EXR")
                exr_groups[SequenceStemKey(entry.path())].push_back(entry.path());
            else if (ext == L".dds" || ext == L".DDS")
                dds_groups[SequenceStemKey(entry.path())].push_back(entry.path());
        }

        if (exr_groups.empty() && dds_groups.empty())
        {
            error = L"No EXR or DDS files found in the folder.";
            return false;
        }

        if (exr_groups.empty())
        {
            auto best = dds_groups.begin();
            for (auto it = dds_groups.begin(); it != dds_groups.end(); ++it)
            {
                std::sort(it->second.begin(), it->second.end());
                if (it->second.size() > best->second.size())
                    best = it;
            }

            result.selected_stem = best->first;
            result.files = best->second;
            size_t total_files = 0;
            for (const auto& group : dds_groups)
                total_files += group.second.size();
            result.ignored_files = total_files - result.files.size();
            result.is_dds_bc6u = true;
            return ProbeDdsBc6uFile(result.files.front(), result.first_frame, error);
        }

        auto best = exr_groups.begin();
        for (auto it = exr_groups.begin(); it != exr_groups.end(); ++it)
        {
            std::sort(it->second.begin(), it->second.end());
            if (it->second.size() > best->second.size())
                best = it;
        }

        result.selected_stem = best->first;
        result.files = best->second;
        size_t total_files = 0;
        for (const auto& group : exr_groups)
            total_files += group.second.size();
        result.ignored_files = total_files - result.files.size();

        result.first_frame.path = result.files.front();
        InputFile file(result.first_frame.path.string().c_str());
        const Header& header = file.header();
        const IMATH_NAMESPACE::Box2i dw = header.dataWindow();
        result.first_frame.width = dw.max.x - dw.min.x + 1;
        result.first_frame.height = dw.max.y - dw.min.y + 1;
        result.first_frame.display_width = result.first_frame.width;
        result.first_frame.display_height = result.first_frame.height;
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
