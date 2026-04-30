#include "exr_loader.h"
#include "cuda_dwab_decoder.h"
#include "cuda_tonemap.h"

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

extern "C"
{
struct DwabNativeDecodedFrame
{
    int width;
    int height;
    double decode_ms;
    uint16_t* rgba_half;
    size_t rgba_half_count;
    wchar_t* decoder_name;
};

struct DwabNativePreparedFrame
{
    CudaDwabPreparedFrame prepared;
};
}

namespace
{
void CopyString(wchar_t* dst, int dst_chars, const std::wstring& src)
{
    if (!dst || dst_chars <= 0)
        return;

    const size_t limit = static_cast<size_t>(dst_chars - 1);
    const size_t count = std::min(limit, src.size());
    if (count > 0)
        std::wmemcpy(dst, src.c_str(), count);
    dst[count] = L'\0';
}

wchar_t* CloneWideString(const std::wstring& src)
{
    wchar_t* result = new wchar_t[src.size() + 1];
    if (!src.empty())
        std::wmemcpy(result, src.c_str(), src.size());
    result[src.size()] = L'\0';
    return result;
}
}

extern "C" __declspec(dllexport) int dwab_decode_frame_rgba_half(
    const wchar_t* path,
    DwabNativeDecodedFrame* out_frame,
    wchar_t* error,
    int error_chars)
{
    if (!out_frame)
    {
        CopyString(error, error_chars, L"Output frame pointer is null.");
        return 0;
    }

    *out_frame = {};
    if (!path || path[0] == L'\0')
    {
        CopyString(error, error_chars, L"Input path is empty.");
        return 0;
    }

    DecodedFrame decoded;
    std::wstring decode_error;
    if (!LoadExrFrame(std::filesystem::path(path), 0.0f, true, false, decoded, decode_error))
    {
        CopyString(error, error_chars, decode_error);
        return 0;
    }

    if (decoded.width <= 0 || decoded.height <= 0 || decoded.rgba_half.empty())
    {
        CopyString(error, error_chars, L"Decoded frame does not contain RGBA half pixels.");
        return 0;
    }

    const size_t value_count = decoded.rgba_half.size();
    uint16_t* pixels = new uint16_t[value_count];
    std::copy(decoded.rgba_half.begin(), decoded.rgba_half.end(), pixels);

    out_frame->width = decoded.width;
    out_frame->height = decoded.height;
    out_frame->decode_ms = decoded.decode_ms;
    out_frame->rgba_half = pixels;
    out_frame->rgba_half_count = value_count;
    out_frame->decoder_name = CloneWideString(decoded.decoder_name);
    return 1;
}

extern "C" __declspec(dllexport) int dwab_prepare_frame_cuda_input(
    const wchar_t* path,
    int chunk_threads,
    DwabNativePreparedFrame** out_prepared,
    int* out_width,
    int* out_height,
    double* out_prepare_ms,
    wchar_t* error,
    int error_chars)
{
    if (!out_prepared)
    {
        CopyString(error, error_chars, L"Output prepared pointer is null.");
        return 0;
    }

    *out_prepared = nullptr;
    if (out_width) *out_width = 0;
    if (out_height) *out_height = 0;
    if (out_prepare_ms) *out_prepare_ms = 0.0;

    if (!path || path[0] == L'\0')
    {
        CopyString(error, error_chars, L"Input path is empty.");
        return 0;
    }

    auto* prepared = new DwabNativePreparedFrame();
    std::wstring prepare_error;
    if (!PrepareDwabFrameCudaInput(std::filesystem::path(path), std::max(1, chunk_threads), prepared->prepared, prepare_error))
    {
        delete prepared;
        CopyString(error, error_chars, prepare_error);
        return 0;
    }

    if (out_width) *out_width = prepared->prepared.width;
    if (out_height) *out_height = prepared->prepared.height;
    if (out_prepare_ms) *out_prepare_ms = prepared->prepared.prepare_ms;
    *out_prepared = prepared;
    return 1;
}

extern "C" __declspec(dllexport) int dwab_reconstruct_prepared_rgba_half(
    DwabNativePreparedFrame* prepared,
    DwabNativeDecodedFrame* out_frame,
    wchar_t* error,
    int error_chars)
{
    if (!out_frame)
    {
        CopyString(error, error_chars, L"Output frame pointer is null.");
        return 0;
    }

    *out_frame = {};
    if (!prepared)
    {
        CopyString(error, error_chars, L"Prepared frame pointer is null.");
        return 0;
    }

    DecodedFrame decoded;
    std::wstring reconstruct_error;
    if (!ReconstructPreparedDwabFrameCuda(prepared->prepared, false, decoded, reconstruct_error))
    {
        CopyString(error, error_chars, reconstruct_error);
        return 0;
    }

    if (decoded.width <= 0 || decoded.height <= 0 || decoded.rgba_half.empty())
    {
        CopyString(error, error_chars, L"Reconstructed frame does not contain RGBA half pixels.");
        return 0;
    }

    const size_t value_count = decoded.rgba_half.size();
    uint16_t* pixels = new uint16_t[value_count];
    std::copy(decoded.rgba_half.begin(), decoded.rgba_half.end(), pixels);

    out_frame->width = decoded.width;
    out_frame->height = decoded.height;
    out_frame->decode_ms = decoded.decode_ms;
    out_frame->rgba_half = pixels;
    out_frame->rgba_half_count = value_count;
    out_frame->decoder_name = CloneWideString(decoded.decoder_name.empty() ? L"CUDA-DWAB-prepared" : decoded.decoder_name);
    return 1;
}

extern "C" __declspec(dllexport) int dwab_reconstruct_prepared_rgba_half_into(
    DwabNativePreparedFrame* prepared,
    uint16_t* out_rgba_half,
    size_t out_rgba_half_count,
    int* out_width,
    int* out_height,
    double* out_decode_ms,
    wchar_t* error,
    int error_chars)
{
    if (!prepared)
    {
        CopyString(error, error_chars, L"Prepared frame pointer is null.");
        return 0;
    }
    if (!out_rgba_half)
    {
        CopyString(error, error_chars, L"Output RGBA half buffer is null.");
        return 0;
    }

    int width = 0;
    int height = 0;
    double decode_ms = 0.0;
    std::wstring reconstruct_error;
    if (!ReconstructPreparedDwabFrameCudaInto(
            prepared->prepared,
            out_rgba_half,
            out_rgba_half_count,
            width,
            height,
            decode_ms,
            reconstruct_error))
    {
        CopyString(error, error_chars, reconstruct_error);
        return 0;
    }

    if (out_width) *out_width = width;
    if (out_height) *out_height = height;
    if (out_decode_ms) *out_decode_ms = decode_ms;
    return 1;
}

extern "C" __declspec(dllexport) int dwab_initialize_d3d11_interop(
    void* d3d11_device,
    wchar_t* error,
    int error_chars)
{
    if (!d3d11_device)
    {
        CopyString(error, error_chars, L"D3D11 device pointer is null.");
        return 0;
    }

    std::wstring init_error;
    if (!CudaInitializeD3D11Interop(static_cast<ID3D11Device*>(d3d11_device), init_error))
    {
        CopyString(error, error_chars, init_error);
        return 0;
    }
    return 1;
}

extern "C" __declspec(dllexport) int dwab_reconstruct_prepared_to_d3d11_texture(
    DwabNativePreparedFrame* prepared,
    void* d3d11_texture,
    wchar_t* error,
    int error_chars)
{
    if (!prepared)
    {
        CopyString(error, error_chars, L"Prepared frame pointer is null.");
        return 0;
    }
    if (!d3d11_texture)
    {
        CopyString(error, error_chars, L"D3D11 texture pointer is null.");
        return 0;
    }

    std::wstring reconstruct_error;
    if (!ReconstructPreparedDwabFrameToD3D11Texture(
            prepared->prepared,
            static_cast<ID3D11Texture2D*>(d3d11_texture),
            reconstruct_error))
    {
        CopyString(error, error_chars, reconstruct_error);
        return 0;
    }
    return 1;
}

extern "C" __declspec(dllexport) void dwab_shutdown_d3d11_interop()
{
    CudaShutdownD3D11Interop();
}

extern "C" __declspec(dllexport) void dwab_release_prepared_frame(DwabNativePreparedFrame* prepared)
{
    delete prepared;
}

extern "C" __declspec(dllexport) void dwab_release_frame(DwabNativeDecodedFrame* frame)
{
    if (!frame)
        return;

    delete[] frame->rgba_half;
    delete[] frame->decoder_name;
    *frame = {};
}
