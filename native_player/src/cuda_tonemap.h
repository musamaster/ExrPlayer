#pragma once

#include <cstdint>
#include <d3d11.h>
#include <string>
#include <vector>

struct CudaD3D12TextureInterop;
struct CudaDwabPreparedFrame;

void CudaLogMessage(const std::wstring& message);
bool CudaSupportsInterop(std::wstring& error);
bool CudaInitializeD3D11Interop(ID3D11Device* device, std::wstring& error);
void CudaShutdownD3D11Interop();

bool CudaTonemapRGBAHalfToBGRA8(
    const uint16_t* rgba_half,
    int width,
    int height,
    float exposure,
    std::vector<uint8_t>& out_bgra,
    std::wstring& error);

bool CudaTonemapRGBAHalfToD3D11Texture(
    const uint16_t* rgba_half,
    int width,
    int height,
    float exposure,
    ID3D11Texture2D* texture,
    std::wstring& error);

bool CudaCopyRGBAHalfDeviceToD3D11Texture(
    const void* device_rgba_half,
    int width,
    int height,
    ID3D11Texture2D* texture,
    std::wstring& error);

bool ReconstructPreparedDwabFrameToD3D11Texture(
    const CudaDwabPreparedFrame& prepared,
    ID3D11Texture2D* texture,
    std::wstring& error);

bool CudaCreateD3D12TextureInterop(
    void* shared_resource_handle,
    uint64_t allocation_size,
    int width,
    int height,
    CudaD3D12TextureInterop*& out_interop,
    std::wstring& error);

bool CudaCopyRGBAHalfDeviceToD3D12Texture(
    CudaD3D12TextureInterop* interop,
    const void* device_rgba_half,
    int width,
    int height,
    std::wstring& error);

void CudaDestroyD3D12TextureInterop(CudaD3D12TextureInterop* interop);
