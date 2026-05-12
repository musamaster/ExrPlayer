#pragma once

#include "dwab_stream_protocol.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace dwab_stream_sizing
{
constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr int kRingGuardSlots = 4;
constexpr int kDefaultPlaybackFps = 60;
constexpr int kMinimumRunwayFrames = 120;
constexpr int kBaselineRunwayFrames = 780;
constexpr int kPrepareLeadFrames = 128;
constexpr int kDirectStorageDdsActiveWindowFrames = 896;
constexpr int kDirectStorageDdsWarmupFrames = 768;
constexpr int kDirectStorageDdsPrepareLeadFrames = 96;
constexpr int kDirectStorageDdsProducerRunwayFrames = 384;
constexpr int kDirectStorageDdsWarmupTimeoutMs = 12000;

// This is the known-good sequence that led us to the ~780-frame runway:
// 7600 frames at 4156x2592 BC6U, with the slow tail near 18.5ms/frame.
constexpr int kBaselineWidth = 4156;
constexpr int kBaselineHeight = 2592;
constexpr double kBaselineMaxProcessMs = 18.5;
constexpr double kWarmupSafetyScale = 1.05;

struct PlaybackSizing
{
    int warmup_frames = 1;
    int active_window_frames = 1;
    int producer_runway_frames = 1;
    int prepare_ahead_frames = 1;
    uint64_t resident_frame_bytes = 0;
    double estimated_process_ms = 0.0;
};

inline uint64_t EstimateResidentTextureBytes(
    int width,
    int height,
    dwab_stream::TextureFormat format)
{
    if (width <= 0 || height <= 0)
        return 0;

    if (format == dwab_stream::TextureFormat::Bc6u)
    {
        const uint64_t blocks_x = static_cast<uint64_t>((width + 3) / 4);
        const uint64_t blocks_y = static_cast<uint64_t>((height + 3) / 4);
        return blocks_x * blocks_y * 16ull;
    }

    if (format == dwab_stream::TextureFormat::Rgba16Float)
        return static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 8ull;

    return 0;
}

inline double EstimateProcessMs(
    int width,
    int height,
    dwab_stream::TextureFormat format)
{
    const uint64_t frame_bytes = EstimateResidentTextureBytes(width, height, format);
    const uint64_t baseline_bytes = EstimateResidentTextureBytes(
        kBaselineWidth,
        kBaselineHeight,
        dwab_stream::TextureFormat::Bc6u);
    if (frame_bytes == 0 || baseline_bytes == 0)
        return kBaselineMaxProcessMs;

    // The sidecar pipeline cost is dominated by per-pixel/per-block work, so
    // resident texture size gives us a useful first-order startup estimate.
    const double scale = static_cast<double>(frame_bytes) / static_cast<double>(baseline_bytes);
    return std::max(1.0, kBaselineMaxProcessMs * scale);
}

inline int DynamicWarmupFrames(
    int frame_count,
    int width,
    int height,
    dwab_stream::TextureFormat format,
    int playback_fps)
{
    const int total = std::max(1, frame_count);
    const double target_ms = 1000.0 / static_cast<double>(std::max(1, playback_fps));
    const double process_ms = EstimateProcessMs(width, height, format);
    const double deficit_ratio = std::max(0.0, 1.0 - (target_ms / process_ms));
    const int deficit_frames = static_cast<int>(std::ceil(static_cast<double>(total) * deficit_ratio));
    const int safety_frames = deficit_frames > 0
        ? std::max(8, static_cast<int>(std::ceil(static_cast<double>(deficit_frames) * (kWarmupSafetyScale - 1.0))))
        : 0;

    const uint64_t frame_bytes = EstimateResidentTextureBytes(width, height, format);
    const uint64_t baseline_bytes = EstimateResidentTextureBytes(
        kBaselineWidth,
        kBaselineHeight,
        dwab_stream::TextureFormat::Bc6u);
    const double texture_scale = (frame_bytes > 0 && baseline_bytes > 0)
        ? std::sqrt(static_cast<double>(frame_bytes) / static_cast<double>(baseline_bytes))
        : 1.0;

    // The deficit math answers "how many frames are needed to catch average
    // producer lag." High-resolution playback also needs a runway floor for
    // decode entropy spikes, OS jitter, and loop/seek recovery. Scale that
    // floor by resident texture footprint, then let the caller clamp by VRAM.
    const int texture_runway_floor = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(kBaselineRunwayFrames) * std::max(0.25, texture_scale))),
        kMinimumRunwayFrames,
        total);
    return std::clamp(std::max(texture_runway_floor, deficit_frames + safety_frames), 1, total);
}

inline PlaybackSizing MakePlaybackSizing(
    int frame_count,
    int width,
    int height,
    dwab_stream::TextureFormat format,
    int playback_fps,
    int max_active_frames)
{
    const int total = std::max(1, frame_count);
    const int max_active = std::clamp(max_active_frames, 1, total);
    PlaybackSizing sizing;
    sizing.resident_frame_bytes = EstimateResidentTextureBytes(width, height, format);
    sizing.estimated_process_ms = EstimateProcessMs(width, height, format);
    sizing.warmup_frames = std::min(DynamicWarmupFrames(total, width, height, format, playback_fps), max_active);
    sizing.active_window_frames = sizing.warmup_frames;
    // Playback should consume already-resident frames with the producer mostly
    // silent. Only wake the producer when the runway gets genuinely low; the
    // old high-watermark behavior promoted future frames while hundreds of
    // ready frames were still ahead, which caused visible cadence stalls.
    const int low_watermark = std::max(kMinimumRunwayFrames, playback_fps * 4);
    sizing.producer_runway_frames = std::clamp(
        low_watermark,
        1,
        sizing.active_window_frames);
    sizing.prepare_ahead_frames = std::min(total, sizing.active_window_frames + kPrepareLeadFrames);
    return sizing;
}
}
