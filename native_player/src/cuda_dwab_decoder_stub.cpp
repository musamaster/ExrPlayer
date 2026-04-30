#include "cuda_dwab_decoder.h"

CudaDwabPreparedFrame::~CudaDwabPreparedFrame() = default;
CudaDwabPreparedFrame::CudaDwabPreparedFrame(CudaDwabPreparedFrame&&) noexcept = default;
CudaDwabPreparedFrame& CudaDwabPreparedFrame::operator=(CudaDwabPreparedFrame&&) noexcept = default;

bool LoadDwabFrameCuda(
    const std::filesystem::path&,
    DecodedFrame&,
    std::wstring& error)
{
    error = L"CUDA DWAB decoder is not enabled in this build.";
    return false;
}

bool PrepareDwabFrameCudaInput(
    const std::filesystem::path&,
    int,
    CudaDwabPreparedFrame&,
    std::wstring& error)
{
    error = L"CUDA DWAB decoder is not enabled in this build.";
    return false;
}

bool ReconstructPreparedDwabFrameCuda(
    const CudaDwabPreparedFrame&,
    bool,
    DecodedFrame&,
    std::wstring& error)
{
    error = L"CUDA DWAB decoder is not enabled in this build.";
    return false;
}

bool ReconstructPreparedDwabFrameCudaInto(
    const CudaDwabPreparedFrame&,
    uint16_t*,
    size_t,
    int&,
    int&,
    double&,
    std::wstring& error)
{
    error = L"CUDA DWAB decoder is not enabled in this build.";
    return false;
}

bool ReconstructPreparedDwabFrameCudaDevice(
    const CudaDwabPreparedFrame&,
    const void*&,
    int&,
    int&,
    std::wstring& error)
{
    error = L"CUDA DWAB decoder is not enabled in this build.";
    return false;
}

bool ReconstructPreparedDwabFrameToD3D11Texture(
    const CudaDwabPreparedFrame&,
    ID3D11Texture2D*,
    std::wstring& error)
{
    error = L"CUDA DWAB decoder is not enabled in this build.";
    return false;
}
