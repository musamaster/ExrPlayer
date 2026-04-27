#pragma once

#include "exr_loader.h"
#include "sequence_probe.h"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

struct PlaybackCoreFrameSlot
{
    bool ready = false;
    bool loading = false;
    bool uploaded = false;
    DecodedFrame frame;
};

struct PlaybackCoreOptions
{
    int workers = 0;
    bool prefer_cuda = true;
    float exposure = 0.0f;
    int startup_runway = 12;
    std::function<void(int)> on_frame_decoded;
};

struct PlaybackBenchmarkResult
{
    int frames_presented = 0;
    int drops = 0;
    double elapsed_ms = 0.0;
};

class PlaybackCore
{
public:
    PlaybackCore() = default;
    ~PlaybackCore();

    bool Open(const std::filesystem::path& folder, const PlaybackCoreOptions& options, std::wstring& error);
    void Close();

    void RequestForwardWindow(int center, int ahead);
    void UploadReadyFrames(int start, int budget);
    void UploadAllReadyFrames();
    bool DecodeToCompletion(bool full_gpu);
    void SetDecodePaused(bool paused);

    PlaybackBenchmarkResult RunPlaybackBenchmark(int fps, int loops, bool require_full_gpu);

    const SequenceProbeResult& Probe() const { return probe_; }
    int FrameCount() const { return static_cast<int>(frames_.size()); }
    int DecodedCount() const { return decoded_count_.load(); }
    int UploadedCount() const { return uploaded_count_.load(); }
    int LastDecodedIndex() const { return last_decoded_.load(); }
    double LastDecodeMs() const { return last_decode_ms_.load(); }
    double AverageDecodeMs() const;
    double DecodeFpsEquivalent() const;
    const std::wstring& LastError() const { return last_error_; }
    std::wstring LastDecoderName() const;
    bool IsReady(int index) const;
    bool TryGetDecodedFrame(int index, DecodedFrame& out) const;
    bool WithDecodedFrame(int index, const std::function<bool(const DecodedFrame&)>& fn) const;
    bool IsUploaded(int index) const;
    void MarkUploaded(int index);

private:
    void StartLoaders();
    void StopLoaders();
    static int WrapFrameIndex(int index, int total);

    PlaybackCoreOptions options_ {};
    SequenceProbeResult probe_;
    std::vector<PlaybackCoreFrameSlot> frames_;
    std::set<size_t> requested_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> stop_ { false };
    std::atomic<bool> decode_paused_ { false };
    std::vector<std::thread> loaders_;
    std::atomic<int> decoded_count_ { 0 };
    std::atomic<int> uploaded_count_ { 0 };
    std::atomic<int> last_decoded_ { -1 };
    std::atomic<double> last_decode_ms_ { 0.0 };
    std::atomic<double> total_decode_ms_ { 0.0 };
    std::wstring last_decoder_name_;
    std::wstring last_error_;
};
