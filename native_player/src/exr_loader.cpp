#include "exr_loader.h"
#include "exr_core_loader.h"
#include "cuda_dwab_decoder.h"
#include "cuda_tonemap.h"

#include <Imath/half.h>
#include <Imath/ImathBox.h>
#include <OpenEXR/ImfChannelList.h>
#include <OpenEXR/ImfFrameBuffer.h>
#include <OpenEXR/ImfHeader.h>
#include <OpenEXR/ImfInputFile.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>

using namespace OPENEXR_IMF_NAMESPACE;

namespace
{
void CpuTonemap(const std::vector<uint16_t>& rgba_half, float exposure, std::vector<uint8_t>& out_bgra)
{
    using Imath::half;
    const size_t pixel_count = rgba_half.size() / 4;
    out_bgra.resize(pixel_count * 4);
    const float exposure_scale = std::exp2(exposure);

    for (size_t i = 0; i < pixel_count; ++i)
    {
        half rh; std::memcpy(&rh, &rgba_half[i * 4 + 0], sizeof(uint16_t));
        half gh; std::memcpy(&gh, &rgba_half[i * 4 + 1], sizeof(uint16_t));
        half bh; std::memcpy(&bh, &rgba_half[i * 4 + 2], sizeof(uint16_t));
        half ah; std::memcpy(&ah, &rgba_half[i * 4 + 3], sizeof(uint16_t));

        auto tone = [exposure_scale](float v) -> uint8_t
        {
            float x = (v < 0.0f ? 0.0f : v) * exposure_scale;
            x = x / (1.0f + x);
            x = std::pow(x, 1.0f / 2.2f);
            if (x < 0.0f) x = 0.0f;
            if (x > 1.0f) x = 1.0f;
            return static_cast<uint8_t>(x * 255.0f + 0.5f);
        };

        out_bgra[i * 4 + 0] = tone(float(bh));
        out_bgra[i * 4 + 1] = tone(float(gh));
        out_bgra[i * 4 + 2] = tone(float(rh));
        float a = float(ah);
        if (a < 0.0f) a = 0.0f;
        if (a > 1.0f) a = 1.0f;
        out_bgra[i * 4 + 3] = static_cast<uint8_t>(a * 255.0f + 0.5f);
    }
}
}

bool LoadExrFrame(
    const std::filesystem::path& path,
    float exposure,
    bool prefer_cuda,
    bool generate_preview_bgra,
    DecodedFrame& out_frame,
    std::wstring& error)
{
    error.clear();

    const bool disable_core = (std::getenv("EXR_PLAYER_DISABLE_CORE") != nullptr);
    const bool disable_cuda_dwab = (std::getenv("EXR_PLAYER_DISABLE_CUDA_DWAB") != nullptr);
    const bool require_cuda_dwab = (std::getenv("EXR_PLAYER_REQUIRE_CUDA_DWAB") != nullptr);

    if (prefer_cuda && !disable_cuda_dwab)
    {
        DecodedFrame cuda_frame;
        std::wstring cuda_error;
        if (LoadDwabFrameCuda(path, cuda_frame, cuda_error))
        {
            if (generate_preview_bgra)
            {
                std::wstring gpu_error;
                bool used_cuda = CudaTonemapRGBAHalfToBGRA8(
                    cuda_frame.rgba_half.data(),
                    cuda_frame.width,
                    cuda_frame.height,
                    exposure,
                    cuda_frame.preview_bgra,
                    gpu_error);
                if (!used_cuda)
                    CpuTonemap(cuda_frame.rgba_half, exposure, cuda_frame.preview_bgra);
            }
            out_frame = std::move(cuda_frame);
            return true;
        }
        if (require_cuda_dwab)
        {
            error = L"Required CUDA DWAB decoder failed: " + cuda_error;
            return false;
        }
    }

    DecodedFrame core_frame;
    std::wstring core_error;
    if (!disable_core && LoadExrFrameCore(path, exposure, prefer_cuda, generate_preview_bgra, core_frame, core_error))
    {
        core_frame.decoder_name = L"OpenEXRCore";
        out_frame = std::move(core_frame);
        return true;
    }

    try
    {
        auto started = std::chrono::high_resolution_clock::now();

        InputFile file(path.string().c_str());
        const IMATH_NAMESPACE::Box2i dw = file.header().dataWindow();
        const int width = dw.max.x - dw.min.x + 1;
        const int height = dw.max.y - dw.min.y + 1;
        const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);

        std::vector<Imath::half> r(pixel_count);
        std::vector<Imath::half> g(pixel_count);
        std::vector<Imath::half> b(pixel_count);
        std::vector<Imath::half> a(pixel_count, Imath::half(1.0f));

        FrameBuffer fb;
        const ptrdiff_t x_stride = sizeof(Imath::half);
        const ptrdiff_t y_stride = sizeof(Imath::half) * width;
        auto base_ptr = [=](Imath::half* ptr) -> char*
        {
            return reinterpret_cast<char*>(ptr - dw.min.x - dw.min.y * width);
        };

        const ChannelList& channels = file.header().channels();
        if (!channels.findChannel("R") || !channels.findChannel("G") || !channels.findChannel("B"))
        {
            error = L"Expected R, G, B channels.";
            return false;
        }

        fb.insert("R", Slice(HALF, base_ptr(r.data()), x_stride, y_stride));
        fb.insert("G", Slice(HALF, base_ptr(g.data()), x_stride, y_stride));
        fb.insert("B", Slice(HALF, base_ptr(b.data()), x_stride, y_stride));
        if (channels.findChannel("A"))
        {
            fb.insert("A", Slice(HALF, base_ptr(a.data()), x_stride, y_stride));
        }

        file.setFrameBuffer(fb);
        file.readPixels(dw.min.y, dw.max.y);

        out_frame.width = width;
        out_frame.height = height;
        out_frame.rgba_half.resize(pixel_count * 4);

        for (size_t i = 0; i < pixel_count; ++i)
        {
            out_frame.rgba_half[i * 4 + 0] = r[i].bits();
            out_frame.rgba_half[i * 4 + 1] = g[i].bits();
            out_frame.rgba_half[i * 4 + 2] = b[i].bits();
            out_frame.rgba_half[i * 4 + 3] = a[i].bits();
        }

        if (generate_preview_bgra)
        {
            std::wstring gpu_error;
            bool used_cuda = false;
            if (prefer_cuda)
            {
                used_cuda = CudaTonemapRGBAHalfToBGRA8(
                    out_frame.rgba_half.data(),
                    width,
                    height,
                    exposure,
                    out_frame.preview_bgra,
                    gpu_error);
            }
            if (!used_cuda)
            {
                CpuTonemap(out_frame.rgba_half, exposure, out_frame.preview_bgra);
            }
        }

        auto ended = std::chrono::high_resolution_clock::now();
        out_frame.decode_ms =
            std::chrono::duration<double, std::milli>(ended - started).count();
        out_frame.decoder_name = L"ImfInputFile";
        return true;
    }
    catch (const std::exception& ex)
    {
        error = disable_core
            ? (L"Fallback failed: " + std::wstring(ex.what(), ex.what() + std::strlen(ex.what())))
            : (L"Core path failed: " + core_error + L" | Fallback failed: " +
               std::wstring(ex.what(), ex.what() + std::strlen(ex.what())));
        return false;
    }
}
