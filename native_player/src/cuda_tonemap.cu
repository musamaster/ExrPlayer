#include "cuda_tonemap.h"

#include <exr_decoder/cuda_dwab_decoder.h>

#include <cuda_d3d11_interop.h>
#include <cuda_fp16.h>
#include <cuda_runtime.h>

#include <dxgi.h>
#include <windows.h>

#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace
{
std::wstring ToWString(const char* text)
{
    if (!text) return L"";
    return std::wstring(text, text + std::strlen(text));
}

void AppendLogLine(const std::wstring& line)
{
    OutputDebugStringW((line + L"\n").c_str());
    std::wofstream out(L"E:\\ExrPlayer\\build\\cuda_interop.log", std::ios::app);
    if (out.is_open())
        out << line << L"\n";
}

__device__ inline unsigned char to_srgb8(float v)
{
    v = fmaxf(v, 0.0f);
    v = v / (1.0f + v);
    v = powf(v, 1.0f / 2.2f);
    v = fminf(fmaxf(v, 0.0f), 1.0f);
    return static_cast<unsigned char>(v * 255.0f + 0.5f);
}

__global__ void tonemap_bgra_kernel(
    const uint16_t* rgba_half,
    unsigned char* out_bgra,
    int pixel_count,
    float exposure_scale)
{
    const int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= pixel_count) return;

    const __half* src = reinterpret_cast<const __half*>(rgba_half + idx * 4);
    const float r = __half2float(src[0]) * exposure_scale;
    const float g = __half2float(src[1]) * exposure_scale;
    const float b = __half2float(src[2]) * exposure_scale;
    const float a = __half2float(src[3]);

    unsigned char* dst = out_bgra + idx * 4;
    dst[0] = to_srgb8(b);
    dst[1] = to_srgb8(g);
    dst[2] = to_srgb8(r);
    dst[3] = static_cast<unsigned char>(fminf(fmaxf(a, 0.0f), 1.0f) * 255.0f + 0.5f);
}

__global__ void tonemap_surface_kernel(
    const uint16_t* rgba_half,
    uchar4* out_surface,
    int width,
    int height,
    size_t stride_bytes,
    float exposure_scale)
{
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;

    const int idx = y * width + x;
    const __half* src = reinterpret_cast<const __half*>(rgba_half + idx * 4);
    const float r = __half2float(src[0]) * exposure_scale;
    const float g = __half2float(src[1]) * exposure_scale;
    const float b = __half2float(src[2]) * exposure_scale;
    const float a = __half2float(src[3]);

    auto* row = reinterpret_cast<uchar4*>(reinterpret_cast<unsigned char*>(out_surface) + y * stride_bytes);
    row[x] = make_uchar4(
        to_srgb8(b),
        to_srgb8(g),
        to_srgb8(r),
        static_cast<unsigned char>(fminf(fmaxf(a, 0.0f), 1.0f) * 255.0f + 0.5f));
}

bool CheckCuda(cudaError_t rc, std::wstring& error, const wchar_t* prefix)
{
    if (rc == cudaSuccess) return true;
    std::wstringstream ss;
    ss << prefix << L": " << ToWString(cudaGetErrorString(rc)) << L" (code " << static_cast<int>(rc) << L")";
    error = ss.str();
    AppendLogLine(error);
    return false;
}

struct UploadCache
{
    std::mutex mutex;
    bool interop_initialized = false;
    ID3D11Device* bound_device = nullptr;
    int cuda_device = -1;
    uint16_t* device_input = nullptr;
    size_t device_input_capacity = 0;
    std::unordered_map<ID3D11Texture2D*, cudaGraphicsResource*> resources;

    ~UploadCache()
    {
        for (auto& [_, resource] : resources)
        {
            if (resource)
                cudaGraphicsUnregisterResource(resource);
        }
        if (device_input)
            cudaFree(device_input);
    }
};

UploadCache& GetUploadCache()
{
    static UploadCache cache;
    return cache;
}

bool EnsureDeviceInputCapacity(size_t bytes, std::wstring& error)
{
    auto& cache = GetUploadCache();
    if (cache.device_input_capacity >= bytes)
        return true;

    if (cache.device_input)
    {
        cudaFree(cache.device_input);
        cache.device_input = nullptr;
        cache.device_input_capacity = 0;
    }

    cudaError_t rc = cudaMalloc(&cache.device_input, bytes);
    if (!CheckCuda(rc, error, L"cudaMalloc(persistent input) failed"))
        return false;

    cache.device_input_capacity = bytes;
    return true;
}

cudaGraphicsResource* GetOrRegisterTextureResource(ID3D11Texture2D* texture, std::wstring& error)
{
    auto& cache = GetUploadCache();
    auto found = cache.resources.find(texture);
    if (found != cache.resources.end())
        return found->second;

    cudaGraphicsResource* resource = nullptr;
    const cudaError_t rc =
        cudaGraphicsD3D11RegisterResource(&resource, texture, cudaGraphicsRegisterFlagsNone);
    if (!CheckCuda(rc, error, L"cudaGraphicsD3D11RegisterResource failed"))
        return nullptr;

    cache.resources.emplace(texture, resource);
    return resource;
}

void LogTextureDesc(ID3D11Texture2D* texture)
{
    if (!texture) return;
    D3D11_TEXTURE2D_DESC desc {};
    texture->GetDesc(&desc);
    std::wstringstream ss;
    ss << L"Texture desc width=" << desc.Width
       << L" height=" << desc.Height
       << L" format=" << static_cast<unsigned>(desc.Format)
       << L" usage=" << static_cast<unsigned>(desc.Usage)
       << L" bind=" << static_cast<unsigned>(desc.BindFlags)
       << L" cpuAccess=" << static_cast<unsigned>(desc.CPUAccessFlags)
       << L" misc=" << static_cast<unsigned>(desc.MiscFlags)
       << L" sampleCount=" << desc.SampleDesc.Count;
    AppendLogLine(ss.str());
}
}

void CudaLogMessage(const std::wstring& message)
{
    AppendLogLine(message);
}

bool CudaSupportsInterop(std::wstring& error)
{
    error.clear();
    int count = 0;
    const cudaError_t rc = cudaGetDeviceCount(&count);
    if (rc != cudaSuccess)
    {
        error = L"cudaGetDeviceCount failed.";
        AppendLogLine(error);
        return false;
    }
    if (count <= 0)
    {
        error = L"No CUDA device found.";
        AppendLogLine(error);
        return false;
    }
    {
        std::wstringstream ss;
        ss << L"CUDA devices available: " << count;
        AppendLogLine(ss.str());
    }
    return true;
}

bool CudaInitializeD3D11Interop(ID3D11Device* device, std::wstring& error)
{
    error.clear();
    if (!device)
    {
        error = L"D3D11 device is null.";
        AppendLogLine(error);
        return false;
    }

    auto& cache = GetUploadCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (cache.interop_initialized && cache.bound_device == device)
        return true;

    IDXGIDevice* dxgi_device = nullptr;
    IDXGIAdapter* adapter = nullptr;
    cudaError_t rc = cudaSuccess;
    int cuda_device = -1;

    HRESULT hr = device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_device));
    if (FAILED(hr) || !dxgi_device)
    {
        error = L"QueryInterface(IDXGIDevice) failed.";
        AppendLogLine(error);
        return false;
    }

    hr = dxgi_device->GetAdapter(&adapter);
    dxgi_device->Release();
    if (FAILED(hr) || !adapter)
    {
        error = L"IDXGIDevice::GetAdapter failed.";
        AppendLogLine(error);
        return false;
    }

    DXGI_ADAPTER_DESC desc {};
    if (SUCCEEDED(adapter->GetDesc(&desc)))
    {
        std::wstringstream ss;
        ss << L"D3D11 adapter: " << desc.Description
           << L" vendor=" << desc.VendorId
           << L" device=" << desc.DeviceId;
        AppendLogLine(ss.str());
    }

    rc = cudaD3D11GetDevice(&cuda_device, adapter);
    adapter->Release();
    if (!CheckCuda(rc, error, L"cudaD3D11GetDevice failed"))
        return false;

    rc = cudaSetDevice(cuda_device);
    if (!CheckCuda(rc, error, L"cudaSetDevice failed"))
        return false;

    {
        std::wstringstream ss;
        ss << L"Bound CUDA device index " << cuda_device << L" to D3D11 device";
        AppendLogLine(ss.str());
    }

    cache.interop_initialized = true;
    cache.bound_device = device;
    cache.cuda_device = cuda_device;
    return true;
}

void CudaShutdownD3D11Interop()
{
    auto& cache = GetUploadCache();
    std::lock_guard<std::mutex> lock(cache.mutex);

    for (auto& [_, resource] : cache.resources)
    {
        if (resource)
            cudaGraphicsUnregisterResource(resource);
    }
    cache.resources.clear();
    cache.interop_initialized = false;
    cache.bound_device = nullptr;
    cache.cuda_device = -1;

    if (cache.device_input)
    {
        cudaFree(cache.device_input);
        cache.device_input = nullptr;
        cache.device_input_capacity = 0;
    }
}

bool CudaTonemapRGBAHalfToBGRA8(
    const uint16_t* rgba_half,
    int width,
    int height,
    float exposure,
    std::vector<uint8_t>& out_bgra,
    std::wstring& error)
{
    error.clear();
    const int pixel_count = width * height;
    if (pixel_count <= 0) return false;

    out_bgra.resize(static_cast<size_t>(pixel_count) * 4);

    uint16_t* device_in = nullptr;
    unsigned char* device_out = nullptr;
    const size_t in_size = static_cast<size_t>(pixel_count) * 4 * sizeof(uint16_t);
    const size_t out_size = static_cast<size_t>(pixel_count) * 4;

    cudaError_t rc = cudaMalloc(&device_in, in_size);
    if (!CheckCuda(rc, error, L"cudaMalloc(input) failed")) return false;

    rc = cudaMalloc(&device_out, out_size);
    if (!CheckCuda(rc, error, L"cudaMalloc(output) failed"))
    {
        cudaFree(device_in);
        return false;
    }

    rc = cudaMemcpy(device_in, rgba_half, in_size, cudaMemcpyHostToDevice);
    if (rc == cudaSuccess)
    {
        const int block_size = 256;
        const int grid_size = (pixel_count + block_size - 1) / block_size;
        tonemap_bgra_kernel<<<grid_size, block_size>>>(device_in, device_out, pixel_count, exp2f(exposure));
        rc = cudaGetLastError();
    }

    if (rc == cudaSuccess)
    {
        rc = cudaMemcpy(out_bgra.data(), device_out, out_size, cudaMemcpyDeviceToHost);
    }

    cudaFree(device_out);
    cudaFree(device_in);

    if (!CheckCuda(rc, error, L"CUDA tonemap failed")) return false;
    return true;
}

bool CudaTonemapRGBAHalfToD3D11Texture(
    const uint16_t* rgba_half,
    int width,
    int height,
    float exposure,
    ID3D11Texture2D* texture,
    std::wstring& error)
{
    error.clear();
    if (!texture)
    {
        error = L"Texture is null.";
        AppendLogLine(error);
        return false;
    }

    const int pixel_count = width * height;
    if (pixel_count <= 0)
    {
        error = L"Invalid frame dimensions.";
        AppendLogLine(error);
        return false;
    }

    auto& cache = GetUploadCache();
    std::lock_guard<std::mutex> lock(cache.mutex);

    cudaGraphicsResource* gfx = nullptr;
    cudaArray_t texture_array = nullptr;
    const size_t in_size = static_cast<size_t>(pixel_count) * 4 * sizeof(uint16_t);

    if (!EnsureDeviceInputCapacity(in_size, error))
        return false;

    cudaError_t rc = cudaMemcpy(cache.device_input, rgba_half, in_size, cudaMemcpyHostToDevice);
    if (!CheckCuda(rc, error, L"cudaMemcpy(host->device) failed"))
        return false;

    gfx = GetOrRegisterTextureResource(texture, error);
    if (!gfx)
    {
        AppendLogLine(L"RegisterResource failed for texture pointer.");
        return false;
    }

    rc = cudaGraphicsMapResources(1, &gfx);
    if (rc == cudaSuccess)
        rc = cudaGraphicsSubResourceGetMappedArray(&texture_array, gfx, 0, 0);

    uchar4* surface_ptr = nullptr;
    size_t stride_bytes = 0;
    if (rc == cudaSuccess)
        rc = cudaMallocPitch(reinterpret_cast<void**>(&surface_ptr), &stride_bytes, static_cast<size_t>(width) * sizeof(uchar4), static_cast<size_t>(height));

    if (rc == cudaSuccess)
    {
        const dim3 block(16, 16);
        const dim3 grid((width + block.x - 1) / block.x, (height + block.y - 1) / block.y);
        tonemap_surface_kernel<<<grid, block>>>(cache.device_input, surface_ptr, width, height, stride_bytes, exp2f(exposure));
        rc = cudaGetLastError();
    }

    if (rc == cudaSuccess)
    {
        rc = cudaMemcpy2DToArray(
            texture_array,
            0,
            0,
            surface_ptr,
            stride_bytes,
            static_cast<size_t>(width) * sizeof(uchar4),
            static_cast<size_t>(height),
            cudaMemcpyDeviceToDevice);
    }

    if (surface_ptr) cudaFree(surface_ptr);
    if (gfx)
    {
        cudaGraphicsUnmapResources(1, &gfx);
    }

    if (!CheckCuda(rc, error, L"CUDA D3D11 upload failed")) return false;
    return true;
}

bool ReconstructPreparedDwabFrameToD3D11Texture(
    const CudaDwabPreparedFrame& prepared,
    ID3D11Texture2D* texture,
    std::wstring& error)
{
    error.clear();
    if (!texture)
    {
        error = L"Target D3D11 texture is null.";
        return false;
    }

    const void* device_rgba_half = nullptr;
    int width = 0;
    int height = 0;
    if (!ReconstructPreparedDwabFrameCudaDevice(prepared, device_rgba_half, width, height, error))
        return false;

    return CudaCopyRGBAHalfDeviceToD3D11Texture(
        device_rgba_half,
        width,
        height,
        texture,
        error);
}

bool CudaCopyRGBAHalfDeviceToD3D11Texture(
    const void* device_rgba_half,
    int width,
    int height,
    ID3D11Texture2D* texture,
    std::wstring& error)
{
    error.clear();
    if (!device_rgba_half)
    {
        error = L"CUDA device source pointer is null.";
        AppendLogLine(error);
        return false;
    }
    if (!texture)
    {
        error = L"Texture is null.";
        AppendLogLine(error);
        return false;
    }
    const int pixel_count = width * height;
    if (pixel_count <= 0)
    {
        error = L"Invalid frame dimensions.";
        AppendLogLine(error);
        return false;
    }

    auto& cache = GetUploadCache();
    std::lock_guard<std::mutex> lock(cache.mutex);

    cudaGetLastError();
    if (cache.cuda_device >= 0)
    {
        if (!CheckCuda(cudaSetDevice(cache.cuda_device), error, L"cudaSetDevice(upload interop) failed"))
            return false;
    }

    const size_t row_bytes = static_cast<size_t>(width) * 4u * sizeof(uint16_t);
    const wchar_t* failed_stage = L"cudaGraphicsMapResources";
    cudaError_t rc = cudaSuccess;

    for (int attempt = 0; attempt < 2; ++attempt)
    {
        cudaGraphicsResource* gfx = GetOrRegisterTextureResource(texture, error);
        if (!gfx)
        {
            AppendLogLine(L"RegisterResource failed for texture pointer.");
            return false;
        }

        cudaArray_t texture_array = nullptr;
        bool mapped = false;
        failed_stage = L"cudaGraphicsMapResources";
        rc = cudaGraphicsMapResources(1, &gfx);
        if (rc == cudaSuccess)
        {
            mapped = true;
            failed_stage = L"cudaGraphicsSubResourceGetMappedArray";
            rc = cudaGraphicsSubResourceGetMappedArray(&texture_array, gfx, 0, 0);
        }

        if (rc == cudaSuccess)
        {
            failed_stage = L"cudaMemcpy2DToArray";
            rc = cudaMemcpy2DToArray(
                texture_array,
                0,
                0,
                device_rgba_half,
                row_bytes,
                row_bytes,
                static_cast<size_t>(height),
                cudaMemcpyDeviceToDevice);
        }

        if (mapped)
        {
            const cudaError_t unmap_rc = cudaGraphicsUnmapResources(1, &gfx);
            if (rc == cudaSuccess && unmap_rc != cudaSuccess)
            {
                failed_stage = L"cudaGraphicsUnmapResources";
                rc = unmap_rc;
            }
        }

        if (rc == cudaSuccess)
            return true;

        auto found = cache.resources.find(texture);
        if (found != cache.resources.end())
        {
            cudaGraphicsUnregisterResource(found->second);
            cache.resources.erase(found);
        }

        cudaGetLastError();
        if (attempt == 0 && rc == cudaErrorInvalidResourceHandle)
        {
            AppendLogLine(L"Retrying CUDA D3D11 upload after invalid resource handle.");
            continue;
        }
        break;
    }

    if (!CheckCuda(rc, error, failed_stage)) return false;
    return false;
}

struct CudaD3D12TextureInterop
{
    cudaExternalMemory_t external_memory = nullptr;
    cudaMipmappedArray_t mipmapped_array = nullptr;
    cudaArray_t array = nullptr;
    cudaStream_t stream = nullptr;
    int width = 0;
    int height = 0;
};

void CudaDestroyD3D12TextureInterop(CudaD3D12TextureInterop* interop);

bool CudaCreateD3D12TextureInterop(
    void* shared_resource_handle,
    uint64_t allocation_size,
    int width,
    int height,
    CudaD3D12TextureInterop*& out_interop,
    std::wstring& error)
{
    error.clear();
    out_interop = nullptr;
    if (!shared_resource_handle)
    {
        error = L"D3D12 shared resource handle is null.";
        AppendLogLine(error);
        return false;
    }
    if (allocation_size == 0 || width <= 0 || height <= 0)
    {
        error = L"Invalid D3D12 external memory import dimensions.";
        AppendLogLine(error);
        return false;
    }

    auto* interop = new CudaD3D12TextureInterop();
    interop->width = width;
    interop->height = height;

    int least_priority = 0;
    int greatest_priority = 0;
    cudaError_t rc = cudaDeviceGetStreamPriorityRange(&least_priority, &greatest_priority);
    if (rc == cudaSuccess)
        rc = cudaStreamCreateWithPriority(&interop->stream, cudaStreamNonBlocking, least_priority);
    if (rc != cudaSuccess)
        rc = cudaStreamCreateWithFlags(&interop->stream, cudaStreamNonBlocking);
    if (rc != cudaSuccess)
    {
        CudaDestroyD3D12TextureInterop(interop);
        return CheckCuda(rc, error, L"CUDA D3D12 low-priority stream creation failed");
    }

    cudaExternalMemoryHandleDesc memory_desc {};
    memory_desc.type = cudaExternalMemoryHandleTypeD3D12Resource;
    memory_desc.handle.win32.handle = shared_resource_handle;
    memory_desc.size = allocation_size;
    memory_desc.flags = cudaExternalMemoryDedicated;

    rc = cudaImportExternalMemory(&interop->external_memory, &memory_desc);
    if (rc == cudaSuccess)
    {
        cudaExternalMemoryMipmappedArrayDesc array_desc {};
        array_desc.offset = 0;
        array_desc.formatDesc = cudaCreateChannelDesc<ushort4>();
        array_desc.extent = make_cudaExtent(static_cast<size_t>(width), static_cast<size_t>(height), 0);
        array_desc.flags = cudaArraySurfaceLoadStore;
        array_desc.numLevels = 1;
        rc = cudaExternalMemoryGetMappedMipmappedArray(&interop->mipmapped_array, interop->external_memory, &array_desc);
    }
    if (rc == cudaSuccess)
        rc = cudaGetMipmappedArrayLevel(&interop->array, interop->mipmapped_array, 0);

    if (rc != cudaSuccess)
    {
        CudaDestroyD3D12TextureInterop(interop);
        return CheckCuda(rc, error, L"CUDA D3D12 external memory import failed");
    }

    out_interop = interop;
    return true;
}

bool CudaCopyRGBAHalfDeviceToD3D12Texture(
    CudaD3D12TextureInterop* interop,
    const void* device_rgba_half,
    int width,
    int height,
    std::wstring& error)
{
    error.clear();
    if (!interop || !interop->array)
    {
        error = L"CUDA D3D12 interop object is not initialized.";
        AppendLogLine(error);
        return false;
    }
    if (!device_rgba_half)
    {
        error = L"CUDA device source pointer is null.";
        AppendLogLine(error);
        return false;
    }
    if (width != interop->width || height != interop->height)
    {
        error = L"CUDA D3D12 copy dimensions do not match imported texture.";
        AppendLogLine(error);
        return false;
    }

    cudaGetLastError();
    const size_t row_bytes = static_cast<size_t>(width) * 4u * sizeof(uint16_t);
    cudaError_t rc = cudaMemcpy2DToArrayAsync(
        interop->array,
        0,
        0,
        device_rgba_half,
        row_bytes,
        row_bytes,
        static_cast<size_t>(height),
        cudaMemcpyDeviceToDevice,
        interop->stream);
    if (rc == cudaSuccess)
        rc = cudaStreamSynchronize(interop->stream);
    return CheckCuda(rc, error, L"CUDA D3D12 texture copy failed");
}

void CudaDestroyD3D12TextureInterop(CudaD3D12TextureInterop* interop)
{
    if (!interop)
        return;
    if (interop->mipmapped_array)
    {
        cudaFreeMipmappedArray(interop->mipmapped_array);
        interop->mipmapped_array = nullptr;
        interop->array = nullptr;
    }
    if (interop->external_memory)
    {
        cudaDestroyExternalMemory(interop->external_memory);
        interop->external_memory = nullptr;
    }
    if (interop->stream)
    {
        cudaStreamDestroy(interop->stream);
        interop->stream = nullptr;
    }
    delete interop;
}
