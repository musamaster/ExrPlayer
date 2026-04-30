#pragma once

#include "CoreMinimal.h"
#include "DwabExternalStreamReceiver.h"
#include "DwabSequenceCache.h"
#include "IMediaCache.h"
#include "IMediaControls.h"
#include "IMediaPlayer.h"
#include "IMediaSamples.h"
#include "IMediaTracks.h"
#include "IMediaView.h"

class IMediaEventSink;
class IMediaOptions;
class IMediaTextureSample;

class FDwabMediaPlayer final
	: public IMediaPlayer
	, protected IMediaCache
	, protected IMediaControls
	, protected IMediaSamples
	, protected IMediaTracks
	, public IMediaView
{
public:
	explicit FDwabMediaPlayer(IMediaEventSink& InEventSink);
	virtual ~FDwabMediaPlayer();

	virtual void Close() override;
	virtual IMediaCache& GetCache() override;
	virtual IMediaControls& GetControls() override;
	virtual FString GetInfo() const override;
	virtual FVariant GetMediaInfo(FName InfoName) const override;
	virtual FGuid GetPlayerPluginGUID() const override;
	virtual IMediaSamples& GetSamples() override;
	virtual FString GetStats() const override;
	virtual IMediaTracks& GetTracks() override;
	virtual FString GetUrl() const override;
	virtual IMediaView& GetView() override;
	virtual bool Open(const FString& Url, const IMediaOptions* Options) override;
	virtual bool Open(const FString& Url, const IMediaOptions* Options, const FMediaPlayerOptions* PlayerOptions) override;
	virtual bool Open(const TSharedRef<FArchive, ESPMode::ThreadSafe>& Archive, const FString& OriginalUrl, const IMediaOptions* Options) override;
	virtual void TickInput(FTimespan DeltaTime, FTimespan Timecode) override;
	virtual bool GetPlayerFeatureFlag(EFeatureFlag Flag) const override;

	virtual bool QueryCacheState(EMediaCacheState State, TRangeSet<FTimespan>& OutTimeRanges) const override;

	virtual bool CanControl(EMediaControl Control) const override;
	virtual FTimespan GetDuration() const override;
	virtual float GetRate() const override;
	virtual EMediaState GetState() const override;
	virtual EMediaStatus GetStatus() const override;
	virtual TRangeSet<float> GetSupportedRates(EMediaRateThinning Thinning) const override;
	virtual FTimespan GetTime() const override;
	virtual bool IsLooping() const override;
	virtual bool Seek(const FTimespan& Time) override;
	virtual bool Seek(const FTimespan& Time, const FMediaSeekParams& AdditionalParams) override;
	virtual bool SetLooping(bool Looping) override;
	virtual bool SetRate(float Rate) override;
	virtual void SetBlockingPlaybackHint(bool bFacadeWillUseBlockingPlayback) override;

	virtual bool FetchVideo(TRange<FTimespan> TimeRange, TSharedPtr<IMediaTextureSample, ESPMode::ThreadSafe>& OutSample) override;
	virtual void FlushSamples() override;
	virtual void SetMinExpectedNextSequenceIndex(TOptional<int32> InNextSequenceIndex) override;
	virtual EFetchBestSampleResult FetchBestVideoSampleForTimeRange(const TRange<FMediaTimeStamp>& TimeRange, TSharedPtr<IMediaTextureSample, ESPMode::ThreadSafe>& OutSample, bool bReverse, bool bConsistentResult) override;
	virtual bool PeekVideoSampleTime(FMediaTimeStamp& TimeStamp) override;
	virtual bool DiscardVideoSamples(const TRange<FMediaTimeStamp>& TimeRange, bool bReverse) override;

	virtual bool GetAudioTrackFormat(int32 TrackIndex, int32 FormatIndex, FMediaAudioTrackFormat& OutFormat) const override;
	virtual int32 GetNumTracks(EMediaTrackType TrackType) const override;
	virtual int32 GetNumTrackFormats(EMediaTrackType TrackType, int32 TrackIndex) const override;
	virtual int32 GetSelectedTrack(EMediaTrackType TrackType) const override;
	virtual FText GetTrackDisplayName(EMediaTrackType TrackType, int32 TrackIndex) const override;
	virtual int32 GetTrackFormat(EMediaTrackType TrackType, int32 TrackIndex) const override;
	virtual FString GetTrackLanguage(EMediaTrackType TrackType, int32 TrackIndex) const override;
	virtual FString GetTrackName(EMediaTrackType TrackType, int32 TrackIndex) const override;
	virtual bool GetVideoTrackFormat(int32 TrackIndex, int32 FormatIndex, FMediaVideoTrackFormat& OutFormat) const override;
	virtual bool SelectTrack(EMediaTrackType TrackType, int32 TrackIndex) override;
	virtual bool SetTrackFormat(EMediaTrackType TrackType, int32 TrackIndex, int32 FormatIndex) override;

private:
	int32 TimeToFrame(const FTimespan& Time) const;
	FTimespan FrameToTime(int32 FrameIndex) const;
	void RequestPlaybackWindow(int32 FrameIndex);
	int32 CurrentPlaybackFrame() const;
	FTimespan EffectiveCurrentTime() const;
	void ResetPlaybackClock(const FTimespan& Time);
	bool IsInitialized() const;
	bool MakeVideoSample(int32 FrameIndex, const FMediaTimeStamp& TimeStamp, TSharedPtr<IMediaTextureSample, ESPMode::ThreadSafe>& OutSample);
	FFrameRate ActiveFrameRate() const;
	FIntPoint ActiveDim() const;
	int32 ActiveFrameCount() const;
	FTimespan ActiveDuration() const;

private:
	IMediaEventSink& EventSink;
	FDwabSequenceCache Cache;
	TUniquePtr<FDwabExternalStreamReceiver> ExternalStream;
	FString CurrentUrl;
	FTimespan CurrentTime = FTimespan::Zero();
	FTimespan PlaybackAnchorTime = FTimespan::Zero();
	double PlaybackAnchorSeconds = 0.0;
	float CurrentRate = 0.0f;
	int32 LastSequencerFrame = INDEX_NONE;
	double LastSequencerAdvanceSeconds = 0.0;
	bool bLooping = true;
	bool bBlockingPlayback = false;
	bool bAnnouncedVideoFormat = false;
	bool bUsingExternalStream = false;
	EMediaState State = EMediaState::Closed;
	int32 SelectedVideoTrack = INDEX_NONE;
	int32 LastPresentedFrame = INDEX_NONE;
	int32 SuccessfulExternalSampleLogCount = 0;
	int32 FailedExternalSampleLogCount = 0;
	int32 ControlLogCount = 0;
	int32 FetchLogCount = 0;
	uint64 ExternalSamplesReturned = 0;
	uint64 ExternalExactMisses = 0;
	uint64 ExternalInvalidSamples = 0;
	uint64 ExternalRepeatedFrames = 0;
	uint64 ExternalSkippedFrames = 0;
	TOptional<int32> ExpectedNextFrame;
};
