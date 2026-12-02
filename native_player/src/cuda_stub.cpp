#include "cuda_tonemap.h"

void CudaLogMessage(const std::wstring&)
{
}

bool CudaSupportsInterop(std::wstring& error)
{
    error = L"CUDA is not enabled in this build.";
    return false;
}

bool CudaInitializeD3D11Interop(ID3D11Device*, std::wstring& error)
{
    error = L"CUDA interop is not enabled in this build.";
    return false;
}

void CudaShutdownD3D11Interop()
{
}

bool CudaTonemapRGBAHalfToBGRA8(
    const uint16_t*,
    int,
    int,
    float,
    std::vector<uint8_t>&,
    std::wstring& error)
{
    error = L"CUDA is not enabled in this build.";
    return false;
}

bool CudaTonemapRGBAHalfToD3D11Texture(
    const uint16_t*,
    int,
    int,
    float,
    ID3D11Texture2D*,
    std::wstring& error)
{
    error = L"CUDA interop is not enabled in this build.";
    return false;
}

bool CudaCopyRGBAHalfDeviceToD3D11Texture(
    const void*,
    int,
    int,
    ID3D11Texture2D*,
    std::wstring& error)
{
    error = L"CUDA interop is not enabled in this build.";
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

bool CudaCreateD3D12TextureInterop(
    void*,
    uint64_t,
    int,
    int,
    CudaD3D12TextureInterop*& out_interop,
    std::wstring& error)
{
    out_interop = nullptr;
    error = L"CUDA interop is not enabled in this build.";
    return false;
}

bool CudaCopyRGBAHalfDeviceToD3D12Texture(
    CudaD3D12TextureInterop*,
    const void*,
    int,
    int,
    std::wstring& error)
{
    error = L"CUDA interop is not enabled in this build.";
    return false;
}

void CudaDestroyD3D12TextureInterop(CudaD3D12TextureInterop*)
{
}
