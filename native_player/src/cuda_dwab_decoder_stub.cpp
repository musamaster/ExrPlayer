#include "cuda_dwab_decoder.h"

bool LoadDwabFrameCuda(
    const std::filesystem::path&,
    DecodedFrame&,
    std::wstring& error)
{
    error = L"CUDA DWAB decoder is not enabled in this build.";
    return false;
}
