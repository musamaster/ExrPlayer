#include "exr_loader.h"

#include <iostream>
#include <string>

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2)
    {
        std::wcerr << L"Usage: core_bench <frame.exr> [exposure]\n";
        return 1;
    }

    const std::filesystem::path path = argv[1];
    float exposure = 0.0f;
    if (argc >= 3)
        exposure = std::stof(argv[2]);

    DecodedFrame frame;
    std::wstring error;
    if (!LoadExrFrame(path, exposure, true, true, frame, error))
    {
        std::wcerr << L"Decode failed: " << error << L"\n";
        return 2;
    }

    std::wcout
        << L"decoder=" << frame.decoder_name
        << L" width=" << frame.width
        << L" height=" << frame.height
        << L" decode_ms=" << frame.decode_ms
        << L" preview_bytes=" << frame.preview_bgra.size()
        << L"\n";
    return 0;
}
