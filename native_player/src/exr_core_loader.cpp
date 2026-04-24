#include "exr_core_loader.h"
#include "cuda_tonemap.h"

#include <OpenEXR/openexr_context.h>
#include <OpenEXR/openexr_part.h>
#include <OpenEXR/openexr_chunkio.h>
#include <OpenEXR/openexr_decode.h>
#include <OpenEXR/openexr_attr.h>
#include <OpenEXR/openexr_errors.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>

namespace
{
std::wstring Widen(const char* text)
{
    if (!text) return L"";
    return std::wstring(text, text + std::strlen(text));
}

void CpuTonemapHalf(const std::vector<uint16_t>& rgba_half, float exposure, std::vector<uint8_t>& out_bgra)
{
    out_bgra.resize((rgba_half.size() / 4) * 4);
    const float exposure_scale = std::exp2(exposure);

    auto half_to_float = [](uint16_t bits) -> float
    {
        const uint32_t sign = (bits & 0x8000u) << 16;
        uint32_t exp = (bits >> 10) & 0x1fu;
        uint32_t mant = bits & 0x3ffu;
        uint32_t fbits = 0;

        if (exp == 0)
        {
            if (mant == 0)
            {
                fbits = sign;
            }
            else
            {
                exp = 1;
                while ((mant & 0x400u) == 0)
                {
                    mant <<= 1;
                    --exp;
                }
                mant &= 0x3ffu;
                fbits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
            }
        }
        else if (exp == 31)
        {
            fbits = sign | 0x7f800000u | (mant << 13);
        }
        else
        {
            fbits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
        }

        float out = 0.0f;
        std::memcpy(&out, &fbits, sizeof(float));
        return out;
    };

    auto tone = [exposure_scale](float v) -> uint8_t
    {
        float x = (v < 0.0f ? 0.0f : v) * exposure_scale;
        x = x / (1.0f + x);
        x = std::pow(x, 1.0f / 2.2f);
        if (x < 0.0f) x = 0.0f;
        if (x > 1.0f) x = 1.0f;
        return static_cast<uint8_t>(x * 255.0f + 0.5f);
    };

    for (size_t i = 0; i < rgba_half.size() / 4; ++i)
    {
        const float r = half_to_float(rgba_half[i * 4 + 0]);
        const float g = half_to_float(rgba_half[i * 4 + 1]);
        const float b = half_to_float(rgba_half[i * 4 + 2]);
        const float a = half_to_float(rgba_half[i * 4 + 3]);
        out_bgra[i * 4 + 0] = tone(b);
        out_bgra[i * 4 + 1] = tone(g);
        out_bgra[i * 4 + 2] = tone(r);
        const float clamped_a = (a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a));
        out_bgra[i * 4 + 3] = static_cast<uint8_t>(clamped_a * 255.0f + 0.5f);
    }
}

const exr_attr_chlist_entry_t* FindChannel(const exr_attr_chlist_t* chlist, const char* name)
{
    if (!chlist || !name) return nullptr;
    for (int i = 0; i < chlist->num_channels; ++i)
    {
        const auto& ch = chlist->entries[i];
        if (ch.name.str && std::strcmp(ch.name.str, name) == 0) return &ch;
    }
    return nullptr;
}

int FindDecodeChannel(const exr_decode_pipeline_t& decode, const char* name)
{
    for (int i = 0; i < decode.channel_count; ++i)
    {
        if (decode.channels[i].channel_name && std::strcmp(decode.channels[i].channel_name, name) == 0)
            return i;
    }
    return -1;
}

void InterleavePlanarHalf(
    const std::vector<uint16_t>& r,
    const std::vector<uint16_t>& g,
    const std::vector<uint16_t>& b,
    const std::vector<uint16_t>* a,
    std::vector<uint16_t>& rgba)
{
    const size_t pixel_count = r.size();
    rgba.resize(pixel_count * 4);
    for (size_t i = 0; i < pixel_count; ++i)
    {
        rgba[i * 4 + 0] = r[i];
        rgba[i * 4 + 1] = g[i];
        rgba[i * 4 + 2] = b[i];
        rgba[i * 4 + 3] = a ? (*a)[i] : 0x3c00u;
    }
}
}

bool LoadExrFrameCore(
    const std::filesystem::path& path,
    float exposure,
    bool prefer_cuda,
    bool generate_preview_bgra,
    DecodedFrame& out_frame,
    std::wstring& error)
{
    out_frame = {};
    error.clear();

    exr_context_t ctxt = nullptr;
    exr_context_initializer_t ctxtinit = EXR_DEFAULT_CONTEXT_INITIALIZER;

    auto started = std::chrono::high_resolution_clock::now();
    exr_result_t rv = exr_start_read(&ctxt, path.string().c_str(), &ctxtinit);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"exr_start_read failed: " + Widen(exr_get_default_error_message(rv));
        return false;
    }

    auto finish_context = [&]() {
        if (ctxt) exr_finish(&ctxt);
    };

    exr_attr_box2i_t dw {};
    rv = exr_get_data_window(ctxt, 0, &dw);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"exr_get_data_window failed: " + Widen(exr_get_default_error_message(rv));
        finish_context();
        return false;
    }

    const int width = dw.max.x - dw.min.x + 1;
    const int height = dw.max.y - dw.min.y + 1;
    out_frame.width = width;
    out_frame.height = height;

    const exr_attr_chlist_t* chlist = nullptr;
    rv = exr_get_channels(ctxt, 0, &chlist);
    if (rv != EXR_ERR_SUCCESS || !chlist)
    {
        error = L"exr_get_channels failed: " + Widen(exr_get_default_error_message(rv));
        finish_context();
        return false;
    }

    if (!FindChannel(chlist, "R") || !FindChannel(chlist, "G") || !FindChannel(chlist, "B"))
    {
        error = L"OpenEXRCore path currently expects R/G/B channels.";
        finish_context();
        return false;
    }

    int32_t chunk_count = 0;
    int scanlines_per_chunk = 0;
    rv = exr_get_chunk_count(ctxt, 0, &chunk_count);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"exr_get_chunk_count failed: " + Widen(exr_get_default_error_message(rv));
        finish_context();
        return false;
    }
    rv = exr_get_scanlines_per_chunk(ctxt, 0, &scanlines_per_chunk);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"exr_get_scanlines_per_chunk failed: " + Widen(exr_get_default_error_message(rv));
        finish_context();
        return false;
    }

    const bool planar_output = (std::getenv("EXR_PLAYER_CORE_PLANAR") != nullptr);
    const bool rgb_packed_output = (std::getenv("EXR_PLAYER_CORE_RGB_PACKED") != nullptr);
    const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<uint16_t> planar_r;
    std::vector<uint16_t> planar_g;
    std::vector<uint16_t> planar_b;
    std::vector<uint16_t> planar_a;
    if (rgb_packed_output)
    {
        out_frame.rgba_half.resize(pixel_count * 3);
    }
    else if (planar_output)
    {
        planar_r.resize(pixel_count);
        planar_g.resize(pixel_count);
        planar_b.resize(pixel_count);
    }
    else
    {
        out_frame.rgba_half.resize(pixel_count * 4, 0);
        for (size_t px = 0; px < pixel_count; ++px)
            out_frame.rgba_half[px * 4 + 3] = 0x3c00u;
    }

    exr_chunk_info_t cinfo {};
    rv = exr_read_scanline_chunk_info(ctxt, 0, dw.min.y, &cinfo);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"exr_read_scanline_chunk_info failed: " + Widen(exr_get_default_error_message(rv));
        finish_context();
        return false;
    }

    exr_decode_pipeline_t decode = EXR_DECODE_PIPELINE_INITIALIZER;
    rv = exr_decoding_initialize(ctxt, 0, &cinfo, &decode);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"exr_decoding_initialize failed: " + Widen(exr_get_default_error_message(rv));
        finish_context();
        return false;
    }

    const int r_idx = FindDecodeChannel(decode, "R");
    const int g_idx = FindDecodeChannel(decode, "G");
    const int b_idx = FindDecodeChannel(decode, "B");
    const int a_idx = FindDecodeChannel(decode, "A");
    if (r_idx < 0 || g_idx < 0 || b_idx < 0)
    {
        exr_decoding_destroy(ctxt, &decode);
        finish_context();
        error = L"OpenEXRCore decode pipeline could not find R/G/B channels.";
        return false;
    }

    auto bind_channel = [&](int idx, int component, int start_y) {
        auto& ch = decode.channels[idx];
        uint8_t* base = nullptr;
        if (rgb_packed_output)
        {
            base = reinterpret_cast<uint8_t*>(out_frame.rgba_half.data()) +
                ((static_cast<size_t>(start_y - dw.min.y) * static_cast<size_t>(width) * 3u) +
                 static_cast<size_t>(component)) * sizeof(uint16_t);
            ch.user_pixel_stride = 6;
            ch.user_line_stride = width * 6;
        }
        else if (planar_output)
        {
            std::vector<uint16_t>* plane = nullptr;
            if (component == 0) plane = &planar_r;
            else if (component == 1) plane = &planar_g;
            else if (component == 2) plane = &planar_b;
            else plane = &planar_a;
            if (plane->empty())
                plane->resize(pixel_count);
            base = reinterpret_cast<uint8_t*>(plane->data()) +
                (static_cast<size_t>(start_y - dw.min.y) * static_cast<size_t>(width) * sizeof(uint16_t));
            ch.user_pixel_stride = 2;
            ch.user_line_stride = width * 2;
        }
        else
        {
            base = reinterpret_cast<uint8_t*>(out_frame.rgba_half.data()) +
                ((static_cast<size_t>(start_y - dw.min.y) * static_cast<size_t>(width) * 4u) +
                 static_cast<size_t>(component)) * sizeof(uint16_t);
            ch.user_pixel_stride = 8;
            ch.user_line_stride = width * 8;
        }
        ch.user_data_type = EXR_PIXEL_HALF;
        ch.user_bytes_per_element = 2;
        ch.decode_to_ptr = base;
    };

    bind_channel(r_idx, 0, cinfo.start_y);
    bind_channel(g_idx, 1, cinfo.start_y);
    bind_channel(b_idx, 2, cinfo.start_y);
    if (!rgb_packed_output && a_idx >= 0) bind_channel(a_idx, 3, cinfo.start_y);

    rv = exr_decoding_choose_default_routines(ctxt, 0, &decode);
    if (rv != EXR_ERR_SUCCESS)
    {
        error = L"exr_decoding_choose_default_routines failed: " +
            Widen(exr_get_default_error_message(rv));
        exr_decoding_destroy(ctxt, &decode);
        finish_context();
        return false;
    }

    for (int chunk = 0; chunk < chunk_count; ++chunk)
    {
        if (chunk > 0)
        {
            const int y = dw.min.y + (chunk * scanlines_per_chunk);
            rv = exr_read_scanline_chunk_info(ctxt, 0, y, &cinfo);
            if (rv != EXR_ERR_SUCCESS)
            {
                error = L"exr_read_scanline_chunk_info failed during chunk decode: " +
                    Widen(exr_get_default_error_message(rv));
                exr_decoding_destroy(ctxt, &decode);
                finish_context();
                return false;
            }

            rv = exr_decoding_update(ctxt, 0, &cinfo, &decode);
            if (rv != EXR_ERR_SUCCESS)
            {
                error = L"exr_decoding_update failed: " + Widen(exr_get_default_error_message(rv));
                exr_decoding_destroy(ctxt, &decode);
                finish_context();
                return false;
            }

            bind_channel(r_idx, 0, cinfo.start_y);
            bind_channel(g_idx, 1, cinfo.start_y);
            bind_channel(b_idx, 2, cinfo.start_y);
            if (!rgb_packed_output && a_idx >= 0) bind_channel(a_idx, 3, cinfo.start_y);
        }

        rv = exr_decoding_run(ctxt, 0, &decode);
        if (rv != EXR_ERR_SUCCESS)
        {
            error = L"exr_decoding_run failed: " + Widen(exr_get_default_error_message(rv));
            exr_decoding_destroy(ctxt, &decode);
            finish_context();
            return false;
        }
    }

    exr_decoding_destroy(ctxt, &decode);
    finish_context();

    if (planar_output)
    {
        InterleavePlanarHalf(
            planar_r,
            planar_g,
            planar_b,
            a_idx >= 0 ? &planar_a : nullptr,
            out_frame.rgba_half);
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
            CpuTonemapHalf(out_frame.rgba_half, exposure, out_frame.preview_bgra);
        }
    }

    auto ended = std::chrono::high_resolution_clock::now();
    out_frame.decode_ms = std::chrono::duration<double, std::milli>(ended - started).count();
    return true;
}
