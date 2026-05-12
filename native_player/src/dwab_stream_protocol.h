#pragma once

#include <cstdint>

namespace dwab_stream
{
constexpr uint32_t kMagic = 0x42574144; // DWAB
constexpr uint32_t kVersion = 7;
constexpr uint32_t kMaxSlots = 2048;
constexpr uint32_t kProtectedSlots = 256;
constexpr uint32_t kMaxPathChars = 520;
constexpr uint32_t kMaxNameChars = 64;
constexpr uint32_t kRequestFlagProducerPaused = 1u << 0;

enum class StreamState : uint32_t
{
    Starting = 0,
    Caching = 1,
    Playing = 2,
    Stopped = 3,
    Error = 4
};

enum class TextureFormat : uint32_t
{
    Unknown = 0,
    Rgba16Float = 1,
    Bc6u = 2
};

struct SlotState
{
    int32_t frame_index = -1;
    uint32_t ready = 0;
    uint32_t reserved = 0;
    uint64_t upload_serial = 0;
    uint64_t shared_texture_handle = 0;
    wchar_t shared_texture_name[kMaxNameChars] = {};
};

struct SharedState
{
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint32_t byte_size = sizeof(SharedState);
    uint32_t slot_struct_size = sizeof(SlotState);

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t display_width = 0;
    uint32_t display_height = 0;
    uint32_t frame_count = 0;
    uint32_t slot_count = 0;

    uint32_t fps_num = 60;
    uint32_t fps_den = 1;
    uint32_t state = static_cast<uint32_t>(StreamState::Starting);
    uint32_t direct_gpu_textures = 0;

    uint64_t uploads = 0;
    uint64_t prepares = 0;
    uint64_t fallbacks = 0;
    uint64_t drops = 0;

    uint64_t present_serial = 0;
    int32_t current_frame = 0;
    int32_t resident_count = 0;
    int32_t ram_cached_count = 0;
    int32_t ram_cached_lead = 0;
    int32_t active_window = 0;
    int32_t requested_frame = 0;
    uint32_t request_flags = 0;
    uint64_t request_serial = 0;
    uint32_t texture_format = static_cast<uint32_t>(TextureFormat::Unknown);
    uint32_t compression_flags = 0;
    uint64_t upload_permit_serial = 0;
    uint64_t upload_consumed_serial = 0;
    uint64_t ram_cache_bytes = 0;
    int32_t protected_slots[kProtectedSlots] {};
    wchar_t present_fence_name[kMaxNameChars] {};
    uint64_t slot_present_fence_values[kMaxSlots] {};

    double last_prepare_ms = 0.0;
    double last_upload_ms = 0.0;

    wchar_t stream_name[kMaxNameChars] = {};
    wchar_t sequence_path[kMaxPathChars] = {};

    SlotState slots[kMaxSlots] = {};
};
}
