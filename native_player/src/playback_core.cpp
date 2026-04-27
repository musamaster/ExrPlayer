#include "playback_core.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <windows.h>

PlaybackCore::~PlaybackCore()
{
    Close();
}

bool PlaybackCore::Open(const std::filesystem::path& folder, const PlaybackCoreOptions& options, std::wstring& error)
{
    Close();
    options_ = options;

    if (!ProbeSequenceFolder(folder, probe_, error))
        return false;

    frames_.resize(probe_.files.size());
    decoded_count_ = 0;
    uploaded_count_ = 0;
    last_decoded_ = -1;
    last_decode_ms_ = 0.0;
    total_decode_ms_ = 0.0;
    last_decoder_name_.clear();
    last_error_.clear();
    StartLoaders();
    return true;
}

void PlaybackCore::Close()
{
    StopLoaders();
    probe_ = {};
    frames_.clear();
    {
        std::scoped_lock lock(mutex_);
        requested_.clear();
    }
    decoded_count_ = 0;
    uploaded_count_ = 0;
    last_decoded_ = -1;
    last_decode_ms_ = 0.0;
    total_decode_ms_ = 0.0;
    last_decoder_name_.clear();
    last_error_.clear();
}

void PlaybackCore::StartLoaders()
{
    const unsigned int hw = std::thread::hardware_concurrency();
    const int worker_count = options_.workers > 0
        ? options_.workers
        : std::max(4u, std::min(16u, hw > 0 ? std::max(4u, hw / 2) : 8u));

    stop_ = false;
    loaders_.reserve(static_cast<size_t>(worker_count));
    for (int worker = 0; worker < worker_count; ++worker)
    {
        loaders_.emplace_back([this] {
            SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
            while (!stop_)
            {
                size_t index = std::numeric_limits<size_t>::max();
                {
                    std::unique_lock lock(mutex_);
                    cv_.wait(lock, [this] {
                        return stop_ || (!decode_paused_.load() && !requested_.empty());
                    });
                    if (stop_)
                        return;
                    index = *requested_.begin();
                    requested_.erase(requested_.begin());
                }

                DecodedFrame frame;
                std::wstring error;
                if (LoadExrFrame(
                        probe_.files[index],
                        options_.exposure,
                        options_.prefer_cuda,
                        false,
                        frame,
                        error))
                {
                    std::scoped_lock lock(mutex_);
                    frames_[index].frame = std::move(frame);
                    frames_[index].ready = true;
                    frames_[index].loading = false;
                    last_decode_ms_ = frames_[index].frame.decode_ms;
                    total_decode_ms_ = total_decode_ms_.load() + frames_[index].frame.decode_ms;
                    last_decoder_name_ = frames_[index].frame.decoder_name;
                    last_decoded_ = static_cast<int>(index);
                    ++decoded_count_;
                    if (options_.on_frame_decoded)
                        options_.on_frame_decoded(static_cast<int>(index));
                }
                else
                {
                    std::scoped_lock lock(mutex_);
                    frames_[index].loading = false;
                    last_error_ = std::move(error);
                    stop_ = true;
                    cv_.notify_all();
                    return;
                }
            }
        });
    }
}

void PlaybackCore::SetDecodePaused(bool paused)
{
    decode_paused_ = paused;
    if (!paused)
        cv_.notify_all();
}

void PlaybackCore::StopLoaders()
{
    stop_ = true;
    cv_.notify_all();
    for (auto& loader : loaders_)
    {
        if (loader.joinable())
            loader.join();
    }
    loaders_.clear();
    stop_ = false;
}

int PlaybackCore::WrapFrameIndex(int index, int total)
{
    if (total <= 0) return 0;
    const int wrapped = index % total;
    return wrapped < 0 ? wrapped + total : wrapped;
}

void PlaybackCore::RequestForwardWindow(int center, int ahead)
{
    std::scoped_lock lock(mutex_);
    const int total = static_cast<int>(frames_.size());
    if (total <= 0) return;
    const int end = std::min(total - 1, center + ahead);
    for (int index = std::max(0, center); index <= end; ++index)
    {
        auto& slot = frames_[static_cast<size_t>(index)];
        if (slot.ready || slot.loading)
            continue;
        slot.loading = true;
        requested_.insert(static_cast<size_t>(index));
    }
    cv_.notify_all();
}

void PlaybackCore::UploadReadyFrames(int start, int budget)
{
    if (budget <= 0) return;
    const int total = static_cast<int>(frames_.size());
    int uploaded = 0;
    for (int i = std::max(0, start); i < total && uploaded < budget; ++i)
    {
        auto& slot = frames_[static_cast<size_t>(i)];
        if (!slot.ready || slot.uploaded)
            continue;
        MarkUploaded(i);
        ++uploaded;
    }
}

void PlaybackCore::UploadAllReadyFrames()
{
    for (auto& slot : frames_)
    {
        if (slot.ready && !slot.uploaded)
        {
            MarkUploaded(static_cast<int>(&slot - frames_.data()));
        }
    }
}

bool PlaybackCore::DecodeToCompletion(bool full_gpu)
{
    if (frames_.empty())
        return false;

    RequestForwardWindow(0, static_cast<int>(frames_.size()));
    while (!stop_ && decoded_count_.load() < static_cast<int>(frames_.size()))
    {
        if (full_gpu)
            UploadAllReadyFrames();

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (stop_)
        return false;

    if (full_gpu)
        UploadAllReadyFrames();
    return true;
}

PlaybackBenchmarkResult PlaybackCore::RunPlaybackBenchmark(int fps, int loops, bool require_full_gpu)
{
    PlaybackBenchmarkResult result;
    const int total = static_cast<int>(frames_.size());
    if (total <= 0) return result;

    const auto started = std::chrono::high_resolution_clock::now();
    const int target_frames = total * std::max(1, loops);
    const auto frame_step = std::chrono::duration<double>(1.0 / static_cast<double>(std::max(1, fps)));

    for (int presented = 0; presented < target_frames; ++presented)
    {
        const int target = WrapFrameIndex(presented, total);
        const auto target_time = started + frame_step * presented;

        if (!require_full_gpu)
        {
            RequestForwardWindow(target, fps);
            UploadReadyFrames(target, std::max(8, fps / 2));
        }

        if (!frames_[static_cast<size_t>(target)].uploaded)
            ++result.drops;
        else
            ++result.frames_presented;

        std::this_thread::sleep_until(target_time);
        if (stop_)
            break;
    }

    const auto ended = std::chrono::high_resolution_clock::now();
    result.elapsed_ms = std::chrono::duration<double, std::milli>(ended - started).count();
    return result;
}

double PlaybackCore::AverageDecodeMs() const
{
    const int count = decoded_count_.load();
    return count > 0 ? total_decode_ms_.load() / static_cast<double>(count) : 0.0;
}

double PlaybackCore::DecodeFpsEquivalent() const
{
    const double avg_ms = AverageDecodeMs();
    return avg_ms > 0.0 ? 1000.0 / avg_ms : 0.0;
}

std::wstring PlaybackCore::LastDecoderName() const
{
    std::scoped_lock lock(mutex_);
    return last_decoder_name_;
}

bool PlaybackCore::IsUploaded(int index) const
{
    if (index < 0 || static_cast<size_t>(index) >= frames_.size())
        return false;
    std::scoped_lock lock(mutex_);
    return frames_[static_cast<size_t>(index)].uploaded;
}

bool PlaybackCore::IsReady(int index) const
{
    if (index < 0 || static_cast<size_t>(index) >= frames_.size())
        return false;
    std::scoped_lock lock(mutex_);
    return frames_[static_cast<size_t>(index)].ready;
}

bool PlaybackCore::TryGetDecodedFrame(int index, DecodedFrame& out) const
{
    if (index < 0 || static_cast<size_t>(index) >= frames_.size())
        return false;
    std::scoped_lock lock(mutex_);
    const auto& slot = frames_[static_cast<size_t>(index)];
    if (!slot.ready)
        return false;
    out = slot.frame;
    return true;
}

bool PlaybackCore::WithDecodedFrame(int index, const std::function<bool(const DecodedFrame&)>& fn) const
{
    if (index < 0 || static_cast<size_t>(index) >= frames_.size() || !fn)
        return false;
    std::scoped_lock lock(mutex_);
    const auto& slot = frames_[static_cast<size_t>(index)];
    if (!slot.ready)
        return false;
    return fn(slot.frame);
}

void PlaybackCore::MarkUploaded(int index)
{
    if (index < 0 || static_cast<size_t>(index) >= frames_.size())
        return;
    std::scoped_lock lock(mutex_);
    auto& slot = frames_[static_cast<size_t>(index)];
    if (!slot.uploaded)
    {
        slot.uploaded = true;
        ++uploaded_count_;
    }
}
