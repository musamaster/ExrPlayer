#include "DwabMediaPlayer.h"

#include "DwabMediaSource.h"
#include "DwabMediaTextureSample.h"
#include "IMediaEventSink.h"
#include "IMediaOptions.h"
#include "MediaPlayerOptions.h"

#define LOCTEXT_NAMESPACE "FDwabMediaPlayer"

DEFINE_LOG_CATEGORY_STATIC(LogDwabMediaPlayer, Log, All);

FDwabMediaPlayer::FDwabMediaPlayer(IMediaEventSink& InEventSink)
	: EventSink(InEventSink)
{
}

FDwabMediaPlayer::~FDwabMediaPlayer()
{
	Close();
}

void FDwabMediaPlayer::Close()
{
	Cache.Close();
	if (ExternalStream)
	{
		ExternalStream->Close();
	}
	bUsingExternalStream = false;
	CurrentUrl.Empty();
	CurrentTime = FTimespan::Zero();
	ResetPlaybackClock(FTimespan::Zero());
	CurrentRate = 0.0f;
	LastSequencerFrame = INDEX_NONE;
	LastSequencerAdvanceSeconds = 0.0;
	State = EMediaState::Closed;
	SelectedVideoTrack = INDEX_NONE;
	LastPresentedFrame = INDEX_NONE;
	SuccessfulExternalSampleLogCount = 0;
	FailedExternalSampleLogCount = 0;
	ControlLogCount = 0;
	FetchLogCount = 0;
	ExternalSamplesReturned = 0;
	ExternalExactMisses = 0;
	ExternalInvalidSamples = 0;
	ExternalRepeatedFrames = 0;
	ExternalSkippedFrames = 0;
	bAnnouncedVideoFormat = false;
	EventSink.ReceiveMediaEvent(EMediaEvent::MediaClosed);
}

IMediaCache& FDwabMediaPlayer::GetCache() { return *this; }
IMediaControls& FDwabMediaPlayer::GetControls() { return *this; }
FString FDwabMediaPlayer::GetInfo() const { return bUsingExternalStream && ExternalStream ? ExternalStream->GetInfo() : Cache.GetInfo(); }
IMediaSamples& FDwabMediaPlayer::GetSamples() { return *this; }
IMediaTracks& FDwabMediaPlayer::GetTracks() { return *this; }
FString FDwabMediaPlayer::GetUrl() const { return CurrentUrl; }
IMediaView& FDwabMediaPlayer::GetView() { return *this; }

FVariant FDwabMediaPlayer::GetMediaInfo(FName InfoName) const
{
	return FVariant();
}

FGuid FDwabMediaPlayer::GetPlayerPluginGUID() const
{
	static FGuid PlayerGuid(0xc9c61e6f, 0x47f84710, 0x97eaa02f, 0x6766d7c2);
	return PlayerGuid;
}

FString FDwabMediaPlayer::GetStats() const
{
	if (bUsingExternalStream && ExternalStream)
	{
		return FString::Printf(TEXT("%s playerSamples=%llu exactMisses=%llu invalid=%llu repeated=%llu skipped=%llu"),
			*ExternalStream->GetStats(),
			static_cast<unsigned long long>(ExternalSamplesReturned),
			static_cast<unsigned long long>(ExternalExactMisses),
			static_cast<unsigned long long>(ExternalInvalidSamples),
			static_cast<unsigned long long>(ExternalRepeatedFrames),
			static_cast<unsigned long long>(ExternalSkippedFrames));
	}

	const FDwabSequenceCacheStats Stats = Cache.GetStats();
	return FString::Printf(
		TEXT("DWAB frames=%d capacity=%d resident=%d requested=%d failed=%d current=%d epoch=%llu state=%d"),
		Stats.FrameCount,
		Stats.CacheCapacity,
		Stats.ResidentFrames,
		Stats.RequestedFrames,
		Stats.FailedFrames,
		Stats.CurrentFrame,
		static_cast<unsigned long long>(Stats.RequestEpoch),
		static_cast<int32>(State));
}

bool FDwabMediaPlayer::Open(const FString& Url, const IMediaOptions* Options)
{
	FMediaPlayerOptions PlayerOptions;
	PlayerOptions.SetAllAsOptional();
	return Open(Url, Options, &PlayerOptions);
}

bool FDwabMediaPlayer::Open(const FString& Url, const IMediaOptions* Options, const FMediaPlayerOptions* PlayerOptions)
{
	Close();

	FString Scheme;
	FString Location;
	if (!Url.Split(TEXT("://"), &Scheme, &Location, ESearchCase::CaseSensitive) || Scheme != TEXT("dwab"))
	{
		return false;
	}

	FDwabSequenceOpenParams Params;
	Params.SequencePath = Options ? Options->GetMediaOption(DwabMediaOption::SequencePath, Location) : Location;
	Params.FrameRate.Numerator = Options ? static_cast<int32>(Options->GetMediaOption(DwabMediaOption::FrameRateNumerator, 60LL)) : 60;
	Params.FrameRate.Denominator = Options ? static_cast<int32>(Options->GetMediaOption(DwabMediaOption::FrameRateDenominator, 1LL)) : 1;
	Params.CacheFrames = Options ? static_cast<int32>(Options->GetMediaOption(DwabMediaOption::CacheFrames, 72LL)) : 72;
	Params.StartupCacheFrames = Options ? static_cast<int32>(Options->GetMediaOption(DwabMediaOption::StartupCacheFrames, 72LL)) : 72;
	Params.SyncMode = Options ? static_cast<EDwabMediaSyncMode>(Options->GetMediaOption(DwabMediaOption::SyncMode, static_cast<int64>(EDwabMediaSyncMode::SequencerLocked))) : EDwabMediaSyncMode::SequencerLocked;
	Params.bLoop = Options ? Options->GetMediaOption(DwabMediaOption::Loop, true) : true;
	bLooping = Params.bLoop;

	FString Error;
	ExternalStream = MakeUnique<FDwabExternalStreamReceiver>();
	if (ExternalStream->Open(Params.SequencePath, Error))
	{
		bUsingExternalStream = true;
		UE_LOG(LogDwabMediaPlayer, Display, TEXT("Using DWAB external stream for sequence '%s'."), *Params.SequencePath);
	}
	else
	{
		UE_LOG(LogDwabMediaPlayer, Error, TEXT("DWAB external stream unavailable for sequence '%s': %s"), *Params.SequencePath, *Error);
		ExternalStream.Reset();
		bUsingExternalStream = false;
		State = EMediaState::Error;
		EventSink.ReceiveMediaEvent(EMediaEvent::MediaOpenFailed);
		return false;
	}

	CurrentUrl = Url;
	State = EMediaState::Paused;
	CurrentRate = 0.0f;
	ResetPlaybackClock(FTimespan::Zero());
	LastSequencerFrame = INDEX_NONE;
	LastSequencerAdvanceSeconds = FPlatformTime::Seconds();
	SelectedVideoTrack = 0;
	bAnnouncedVideoFormat = false;
	ExpectedNextFrame.Reset();
	LastPresentedFrame = INDEX_NONE;
	SuccessfulExternalSampleLogCount = 0;
	FailedExternalSampleLogCount = 0;
	ControlLogCount = 0;
	FetchLogCount = 0;
	ExternalSamplesReturned = 0;
	ExternalExactMisses = 0;
	ExternalInvalidSamples = 0;
	ExternalRepeatedFrames = 0;
	ExternalSkippedFrames = 0;
	RequestPlaybackWindow(0);
	EventSink.ReceiveMediaEvent(EMediaEvent::TracksChanged);
	EventSink.ReceiveMediaEvent(EMediaEvent::MediaOpened);
	return true;
}

bool FDwabMediaPlayer::Open(const TSharedRef<FArchive, ESPMode::ThreadSafe>& Archive, const FString& OriginalUrl, const IMediaOptions* Options)
{
	return false;
}

void FDwabMediaPlayer::TickInput(FTimespan DeltaTime, FTimespan Timecode)
{
	if (!bUsingExternalStream)
	{
		Cache.TickInput();
	}
	if (!bAnnouncedVideoFormat && ActiveDim().X > 0 && ActiveDim().Y > 0)
	{
		bAnnouncedVideoFormat = true;
		EventSink.ReceiveMediaEvent(EMediaEvent::TracksChanged);
	}
	if (State == EMediaState::Playing && CurrentRate != 0.0f)
	{
		CurrentTime = EffectiveCurrentTime();
		const FTimespan Duration = GetDuration();
		if (Duration > FTimespan::Zero())
		{
			while (bLooping && CurrentTime >= Duration)
			{
				CurrentTime -= Duration;
			}
			if (CurrentTime < FTimespan::Zero())
			{
				CurrentTime = FTimespan::Zero();
			}
			else if (CurrentTime >= Duration)
			{
				CurrentTime = Duration - FTimespan(1);
			}
		}
	}
	if (!bUsingExternalStream || State == EMediaState::Playing)
	{
		RequestPlaybackWindow(TimeToFrame(CurrentTime));
	}
}

bool FDwabMediaPlayer::GetPlayerFeatureFlag(EFeatureFlag Flag) const
{
	switch (Flag)
	{
	case EFeatureFlag::UsePlaybackTimingV2:
	case EFeatureFlag::PlayerUsesInternalFlushOnSeek:
		return true;
	default:
		return IMediaPlayer::GetPlayerFeatureFlag(Flag);
	}
}

bool FDwabMediaPlayer::QueryCacheState(EMediaCacheState StateToQuery, TRangeSet<FTimespan>& OutTimeRanges) const
{
	if (!IsInitialized())
	{
		return false;
	}

	if (bUsingExternalStream)
	{
		if (StateToQuery == EMediaCacheState::Loaded)
		{
			OutTimeRanges.Add(TRange<FTimespan>(FTimespan::Zero(), ActiveDuration()));
		}
		return true;
	}

	if (StateToQuery == EMediaCacheState::Loaded)
	{
		const int32 FrameCount = Cache.GetFrameCount();
		int32 RangeStart = INDEX_NONE;
		for (int32 FrameIndex = 0; FrameIndex <= FrameCount; ++FrameIndex)
		{
			const bool bResident = FrameIndex < FrameCount && Cache.IsFrameResident(FrameIndex);
			if (bResident && RangeStart == INDEX_NONE)
			{
				RangeStart = FrameIndex;
			}
			else if (!bResident && RangeStart != INDEX_NONE)
			{
				OutTimeRanges.Add(TRange<FTimespan>(FrameToTime(RangeStart), FrameToTime(FrameIndex)));
				RangeStart = INDEX_NONE;
			}
		}
		return true;
	}

	return false;
}

bool FDwabMediaPlayer::CanControl(EMediaControl Control) const
{
	if (Control == EMediaControl::BlockOnFetch)
	{
		return true;
	}

	return IsInitialized() &&
		(Control == EMediaControl::Pause ||
		 Control == EMediaControl::Resume ||
		 Control == EMediaControl::Scrub ||
		 Control == EMediaControl::Seek);
}

FTimespan FDwabMediaPlayer::GetDuration() const { return ActiveDuration(); }
float FDwabMediaPlayer::GetRate() const { return CurrentRate; }
EMediaState FDwabMediaPlayer::GetState() const { return State; }
EMediaStatus FDwabMediaPlayer::GetStatus() const { return EMediaStatus::None; }
FTimespan FDwabMediaPlayer::GetTime() const { return EffectiveCurrentTime(); }
bool FDwabMediaPlayer::IsLooping() const { return bLooping; }

TRangeSet<float> FDwabMediaPlayer::GetSupportedRates(EMediaRateThinning Thinning) const
{
	TRangeSet<float> Rates;
	if (IsInitialized())
	{
		Rates.Add(TRange<float>::Inclusive(-100000.0f, 100000.0f));
	}
	return Rates;
}

bool FDwabMediaPlayer::Seek(const FTimespan& Time)
{
	FMediaSeekParams Params;
	return Seek(Time, Params);
}

bool FDwabMediaPlayer::Seek(const FTimespan& Time, const FMediaSeekParams& AdditionalParams)
{
	if (!IsInitialized())
	{
		return false;
	}

	const FTimespan Duration = GetDuration();
	CurrentTime = Time;
	if (CurrentTime < FTimespan::Zero())
	{
		CurrentTime = FTimespan::Zero();
	}
	else if (Duration > FTimespan::Zero() && CurrentTime >= Duration)
	{
		CurrentTime = Duration - FTimespan(1);
	}
	ResetPlaybackClock(CurrentTime);
	Cache.Seek(TimeToFrame(CurrentTime));
	RequestPlaybackWindow(TimeToFrame(CurrentTime));
	if (ControlLogCount < 32)
	{
		++ControlLogCount;
		UE_LOG(LogDwabMediaPlayer, Display, TEXT("DWAB control seek time=%.3f frame=%d state=%d rate=%.3f"),
			CurrentTime.GetTotalSeconds(),
			TimeToFrame(CurrentTime),
			static_cast<int32>(State),
			CurrentRate);
	}
	EventSink.ReceiveMediaEvent(EMediaEvent::SeekCompleted);
	return true;
}

bool FDwabMediaPlayer::SetLooping(bool Looping)
{
	bLooping = Looping;
	return true;
}

bool FDwabMediaPlayer::SetRate(float Rate)
{
	if (!IsInitialized())
	{
		return false;
	}

	// Sequencer can briefly pulse play then immediately pause while it drives
	// MediaTexture samples through FetchBest(). Treat explicit rate changes as
	// intent, but avoid fighting the inferred Sequencer clock below.
	CurrentTime = EffectiveCurrentTime();
	CurrentRate = Rate;
	State = Rate == 0.0f ? EMediaState::Paused : EMediaState::Playing;
	ResetPlaybackClock(CurrentTime);
	if (State == EMediaState::Playing)
	{
		RequestPlaybackWindow(TimeToFrame(CurrentTime));
	}
	if (ControlLogCount < 32)
	{
		++ControlLogCount;
		UE_LOG(LogDwabMediaPlayer, Display, TEXT("DWAB control rate=%.3f time=%.3f frame=%d state=%d"),
			Rate,
			CurrentTime.GetTotalSeconds(),
			TimeToFrame(CurrentTime),
			static_cast<int32>(State));
	}
	EventSink.ReceiveMediaEvent(Rate == 0.0f ? EMediaEvent::PlaybackSuspended : EMediaEvent::PlaybackResumed);
	return true;
}

void FDwabMediaPlayer::SetBlockingPlaybackHint(bool bFacadeWillUseBlockingPlayback)
{
	// The DWAB player owns its own forward cache. Letting the media facade block
	// on fetch couples Sequencer playback to decode/upload and causes stalls.
	(void)bFacadeWillUseBlockingPlayback;
	bBlockingPlayback = false;
}

bool FDwabMediaPlayer::FetchVideo(TRange<FTimespan> TimeRange, TSharedPtr<IMediaTextureSample, ESPMode::ThreadSafe>& OutSample)
{
	if (!IsInitialized())
	{
		return false;
	}

	FTimespan PickTime = EffectiveCurrentTime();
	if (!bUsingExternalStream && TimeRange.HasLowerBound())
	{
		PickTime = TimeRange.GetLowerBoundValue();
	}
	if (PickTime < FTimespan::Zero())
	{
		PickTime = FTimespan::Zero();
	}

	const int32 FrameIndex = bUsingExternalStream ? CurrentPlaybackFrame() : TimeToFrame(PickTime);
	RequestPlaybackWindow(FrameIndex);

	if (!MakeVideoSample(FrameIndex, FMediaTimeStamp(FrameToTime(FrameIndex)), OutSample))
	{
		if (bUsingExternalStream)
		{
			return false;
		}
		return LastPresentedFrame != INDEX_NONE &&
			MakeVideoSample(LastPresentedFrame, FMediaTimeStamp(FrameToTime(FrameIndex)), OutSample);
	}

	CurrentTime = FrameToTime(FrameIndex);
	if (bUsingExternalStream && FetchLogCount < 48)
	{
		++FetchLogCount;
		UE_LOG(LogDwabMediaPlayer, Verbose, TEXT("DWAB FetchVideo frame=%d time=%.3f state=%d rate=%.3f"),
			FrameIndex,
			CurrentTime.GetTotalSeconds(),
			static_cast<int32>(State),
			CurrentRate);
	}
	return true;
}

void FDwabMediaPlayer::FlushSamples()
{
}

void FDwabMediaPlayer::SetMinExpectedNextSequenceIndex(TOptional<int32> InNextSequenceIndex)
{
	ExpectedNextFrame = InNextSequenceIndex;
	// In sidecar mode this value can be stale while Sequencer is stopped or
	// scrubbing. The actual sample time range below is the reliable authority.
}

IMediaSamples::EFetchBestSampleResult FDwabMediaPlayer::FetchBestVideoSampleForTimeRange(
	const TRange<FMediaTimeStamp>& TimeRange,
	TSharedPtr<IMediaTextureSample, ESPMode::ThreadSafe>& OutSample,
	bool bReverse,
	bool bConsistentResult)
{
	if (!IsInitialized() || !TimeRange.HasLowerBound() || !TimeRange.HasUpperBound())
	{
		return EFetchBestSampleResult::NoSample;
	}

	const FMediaTimeStamp Lower = TimeRange.GetLowerBoundValue();
	const FMediaTimeStamp Upper = TimeRange.GetUpperBoundValue();
	FTimespan PickTime = bReverse ? Lower.Time : Upper.Time - FTimespan(1);
	if (bUsingExternalStream)
	{
		const int32 SequencerFrame = TimeToFrame(PickTime);
		const double NowSeconds = FPlatformTime::Seconds();
		if (SequencerFrame != INDEX_NONE)
		{
			const int32 InternalFrame = TimeToFrame(EffectiveCurrentTime());
			const int32 FrameDelta = LastSequencerFrame == INDEX_NONE ? 0 : SequencerFrame - LastSequencerFrame;
			const double SinceLastSequencer = LastSequencerAdvanceSeconds > 0.0 ? NowSeconds - LastSequencerAdvanceSeconds : 999.0;
			const bool bFrameChanged = LastSequencerFrame != INDEX_NONE && SequencerFrame != LastSequencerFrame;
			const bool bLooksLikePlaybackTick = bFrameChanged && FMath::Abs(FrameDelta) <= 2 && SinceLastSequencer < 0.25;
			const bool bLooksLikeScrub =
				State != EMediaState::Playing ||
				(InternalFrame != INDEX_NONE && FMath::Abs(SequencerFrame - InternalFrame) > 4) ||
				(CurrentRate > 0.0f && FrameDelta < -2) ||
				(CurrentRate < 0.0f && FrameDelta > 2);

			if (bFrameChanged)
			{
				LastSequencerAdvanceSeconds = NowSeconds;
			}

			if (bLooksLikeScrub && !bLooksLikePlaybackTick)
			{
				CurrentTime = FrameToTime(SequencerFrame);
				CurrentRate = 0.0f;
				State = EMediaState::Paused;
				ResetPlaybackClock(CurrentTime);
				if (ControlLogCount < 64)
				{
					++ControlLogCount;
					UE_LOG(LogDwabMediaPlayer, Display, TEXT("DWAB control sequencer scrub frame=%d prev=%d internal=%d"),
						SequencerFrame,
						LastSequencerFrame,
						InternalFrame);
				}
			}
			else if (bFrameChanged && bLooksLikePlaybackTick && State != EMediaState::Playing)
			{
				CurrentTime = FrameToTime(SequencerFrame);
				CurrentRate = FrameDelta >= 0 ? 1.0f : -1.0f;
				State = EMediaState::Playing;
				ResetPlaybackClock(CurrentTime);
				if (ControlLogCount < 64)
				{
					++ControlLogCount;
					UE_LOG(LogDwabMediaPlayer, Display, TEXT("DWAB control inferred sequencer play frame=%d prev=%d rate=%.1f"),
						SequencerFrame,
						LastSequencerFrame,
						CurrentRate);
				}
			}
		}
		if (State == EMediaState::Playing && LastSequencerAdvanceSeconds > 0.0 && (NowSeconds - LastSequencerAdvanceSeconds) > 0.35 && CurrentRate != 0.0f)
		{
			CurrentTime = EffectiveCurrentTime();
			CurrentRate = 0.0f;
			State = EMediaState::Paused;
			ResetPlaybackClock(CurrentTime);
			if (ControlLogCount < 64)
			{
				++ControlLogCount;
				UE_LOG(LogDwabMediaPlayer, Display, TEXT("DWAB control inferred sequencer pause frame=%d"), TimeToFrame(CurrentTime));
			}
		}
		LastSequencerFrame = SequencerFrame;

		PickTime = State == EMediaState::Playing ? EffectiveCurrentTime() : FrameToTime(SequencerFrame == INDEX_NONE ? TimeToFrame(CurrentTime) : SequencerFrame);
	}
	else if (ExpectedNextFrame.IsSet())
	{
		PickTime = FrameToTime(TimeToFrame(FrameToTime(ExpectedNextFrame.GetValue())));
	}
	if (PickTime < FTimespan::Zero())
	{
		PickTime = FTimespan::Zero();
	}
	const int32 FrameIndex = TimeToFrame(PickTime);

	RequestPlaybackWindow(FrameIndex);

	if (!MakeVideoSample(FrameIndex, FMediaTimeStamp(FrameToTime(FrameIndex), Lower.GetIndexValue()), OutSample))
	{
		if (bUsingExternalStream)
		{
			return EFetchBestSampleResult::NoSample;
		}
		if (LastPresentedFrame == INDEX_NONE ||
			!MakeVideoSample(LastPresentedFrame, FMediaTimeStamp(FrameToTime(FrameIndex), Lower.GetIndexValue()), OutSample))
		{
			return EFetchBestSampleResult::NoSample;
		}
	}

	CurrentTime = FrameToTime(FrameIndex);
	if (bUsingExternalStream && FetchLogCount < 48)
	{
		++FetchLogCount;
		UE_LOG(LogDwabMediaPlayer, Verbose, TEXT("DWAB FetchBest frame=%d time=%.3f range=[%.3f %.3f] state=%d rate=%.3f"),
			FrameIndex,
			CurrentTime.GetTotalSeconds(),
			Lower.Time.GetTotalSeconds(),
			Upper.Time.GetTotalSeconds(),
			static_cast<int32>(State),
			CurrentRate);
	}
	return EFetchBestSampleResult::Ok;
}

bool FDwabMediaPlayer::PeekVideoSampleTime(FMediaTimeStamp& TimeStamp)
{
	if (!IsInitialized())
	{
		return false;
	}
	const int32 FrameIndex = TimeToFrame(EffectiveCurrentTime());
	if (FrameIndex == INDEX_NONE)
	{
		return false;
	}
	TimeStamp = FMediaTimeStamp(FrameToTime(FrameIndex));
	return true;
}

bool FDwabMediaPlayer::DiscardVideoSamples(const TRange<FMediaTimeStamp>& TimeRange, bool bReverse)
{
	return true;
}

bool FDwabMediaPlayer::GetAudioTrackFormat(int32 TrackIndex, int32 FormatIndex, FMediaAudioTrackFormat& OutFormat) const { return false; }
int32 FDwabMediaPlayer::GetNumTracks(EMediaTrackType TrackType) const { return TrackType == EMediaTrackType::Video && IsInitialized() ? 1 : 0; }
int32 FDwabMediaPlayer::GetNumTrackFormats(EMediaTrackType TrackType, int32 TrackIndex) const { return GetNumTracks(TrackType) > 0 && TrackIndex == 0 ? 1 : 0; }
int32 FDwabMediaPlayer::GetSelectedTrack(EMediaTrackType TrackType) const { return TrackType == EMediaTrackType::Video ? SelectedVideoTrack : INDEX_NONE; }
FText FDwabMediaPlayer::GetTrackDisplayName(EMediaTrackType TrackType, int32 TrackIndex) const { return TrackType == EMediaTrackType::Video && TrackIndex == 0 ? LOCTEXT("VideoTrack", "DWAB Video") : FText::GetEmpty(); }
int32 FDwabMediaPlayer::GetTrackFormat(EMediaTrackType TrackType, int32 TrackIndex) const { return GetSelectedTrack(TrackType) != INDEX_NONE ? 0 : INDEX_NONE; }
FString FDwabMediaPlayer::GetTrackLanguage(EMediaTrackType TrackType, int32 TrackIndex) const { return FString(); }
FString FDwabMediaPlayer::GetTrackName(EMediaTrackType TrackType, int32 TrackIndex) const { return TrackType == EMediaTrackType::Video && TrackIndex == 0 ? TEXT("VideoTrack") : FString(); }

bool FDwabMediaPlayer::GetVideoTrackFormat(int32 TrackIndex, int32 FormatIndex, FMediaVideoTrackFormat& OutFormat) const
{
	if (!IsInitialized() || TrackIndex != 0 || FormatIndex != 0)
	{
		return false;
	}

	OutFormat.Dim = ActiveDim();
	OutFormat.FrameRate = ActiveFrameRate().AsDecimal();
	OutFormat.FrameRates = TRange<float>(OutFormat.FrameRate);
	OutFormat.TypeName = TEXT("DWAB");
	return true;
}

bool FDwabMediaPlayer::SelectTrack(EMediaTrackType TrackType, int32 TrackIndex)
{
	if (TrackType != EMediaTrackType::Video || (TrackIndex != 0 && TrackIndex != INDEX_NONE))
	{
		return false;
	}
	SelectedVideoTrack = TrackIndex;
	return true;
}

bool FDwabMediaPlayer::SetTrackFormat(EMediaTrackType TrackType, int32 TrackIndex, int32 FormatIndex)
{
	return TrackType == EMediaTrackType::Video && TrackIndex == 0 && FormatIndex == 0;
}

int32 FDwabMediaPlayer::TimeToFrame(const FTimespan& Time) const
{
	const FFrameRate FrameRate = ActiveFrameRate();
	if (!FrameRate.IsValid() || FrameRate.Numerator <= 0)
	{
		return INDEX_NONE;
	}
	const int32 FrameCount = ActiveFrameCount();
	if (FrameCount <= 0)
	{
		return INDEX_NONE;
	}
	const int64 RawFrame = FMath::FloorToInt64(Time.GetTotalSeconds() / FrameRate.AsInterval());
	if (bLooping)
	{
		const int32 Wrapped = static_cast<int32>(RawFrame % FrameCount);
		return Wrapped < 0 ? Wrapped + FrameCount : Wrapped;
	}
	return static_cast<int32>(FMath::Clamp<int64>(RawFrame, 0, FrameCount - 1));
}

FTimespan FDwabMediaPlayer::FrameToTime(int32 FrameIndex) const
{
	const FFrameRate FrameRate = ActiveFrameRate();
	if (!FrameRate.IsValid() || FrameRate.Numerator <= 0)
	{
		return FTimespan::Zero();
	}
	return FTimespan::FromSeconds(static_cast<double>(FrameIndex) * FrameRate.AsInterval());
}

int32 FDwabMediaPlayer::CurrentPlaybackFrame() const
{
	if (!bUsingExternalStream)
	{
		return TimeToFrame(CurrentTime);
	}

	if (State != EMediaState::Playing && ExpectedNextFrame.IsSet())
	{
		return TimeToFrame(CurrentTime);
	}

	return TimeToFrame(EffectiveCurrentTime());
}

FTimespan FDwabMediaPlayer::EffectiveCurrentTime() const
{
	if (!bUsingExternalStream || State != EMediaState::Playing || CurrentRate == 0.0f)
	{
		return CurrentTime;
	}

	FTimespan Time = PlaybackAnchorTime + FTimespan::FromSeconds((FPlatformTime::Seconds() - PlaybackAnchorSeconds) * CurrentRate);
	const FTimespan Duration = ActiveDuration();
	if (Duration > FTimespan::Zero())
	{
		while (bLooping && Time >= Duration)
		{
			Time -= Duration;
		}
		while (bLooping && Time < FTimespan::Zero())
		{
			Time += Duration;
		}
		if (Time < FTimespan::Zero())
		{
			Time = FTimespan::Zero();
		}
		else if (Time >= Duration)
		{
			Time = Duration - FTimespan(1);
		}
	}
	return Time;
}

void FDwabMediaPlayer::ResetPlaybackClock(const FTimespan& Time)
{
	PlaybackAnchorTime = Time;
	PlaybackAnchorSeconds = FPlatformTime::Seconds();
}

void FDwabMediaPlayer::RequestPlaybackWindow(int32 FrameIndex)
{
	if (!IsInitialized() || FrameIndex == INDEX_NONE)
	{
		return;
	}
	if (bUsingExternalStream)
	{
		if (ExternalStream)
		{
			ExternalStream->RequestFrame(FrameIndex);
		}
		return;
	}

	const int32 Capacity = FMath::Max(1, Cache.GetCacheCapacity());
	const int32 AheadFrames = FMath::Clamp(Capacity - 1, 0, FMath::Max(0, Cache.GetFrameCount() - 1));
	const int32 BehindFrames = 0;
	Cache.RequestFrameWindow(FrameIndex, AheadFrames, BehindFrames);
}

bool FDwabMediaPlayer::MakeVideoSample(int32 FrameIndex, const FMediaTimeStamp& TimeStamp, TSharedPtr<IMediaTextureSample, ESPMode::ThreadSafe>& OutSample)
{
	if (bUsingExternalStream && ExternalStream)
	{
		FTextureRHIRef Texture;
		FIntPoint Dim = FIntPoint::ZeroValue;
		uint32 Stride = 0;
		if (!ExternalStream->GetFrameTexture(FrameIndex, Texture, Dim, Stride))
		{
			++ExternalExactMisses;
			return false;
		}
		if (!Texture.IsValid() || Dim.X <= 0 || Dim.Y <= 0 || Stride == 0)
		{
			++ExternalInvalidSamples;
			return false;
		}

		const FTimespan FrameDuration = FTimespan::FromSeconds(ActiveFrameRate().AsInterval());
		TSharedRef<FDwabMediaTextureSample, ESPMode::ThreadSafe> Sample = MakeShared<FDwabMediaTextureSample, ESPMode::ThreadSafe>();
		Sample->Initialize(Texture, Dim, Stride, TimeStamp, FrameDuration);
		if (LastPresentedFrame != INDEX_NONE)
		{
			if (FrameIndex == LastPresentedFrame)
			{
				++ExternalRepeatedFrames;
			}
			else if (FMath::Abs(FrameIndex - LastPresentedFrame) > 1)
			{
				++ExternalSkippedFrames;
			}
		}
		LastPresentedFrame = FrameIndex;
		OutSample = Sample;
		++ExternalSamplesReturned;
		return true;
	}

	FDwabResidentFrame ResidentFrame;
	if (!Cache.GetResidentFrame(FrameIndex, ResidentFrame))
	{
		return false;
	}
	if (!ResidentFrame.Texture.IsValid() || ResidentFrame.Dim.X <= 0 || ResidentFrame.Dim.Y <= 0 || ResidentFrame.Stride == 0)
	{
		return false;
	}

	const FTimespan FrameDuration = FTimespan::FromSeconds(Cache.GetFrameRate().AsInterval());
	TSharedRef<FDwabMediaTextureSample, ESPMode::ThreadSafe> Sample = MakeShared<FDwabMediaTextureSample, ESPMode::ThreadSafe>();
	Sample->Initialize(
		ResidentFrame.Texture,
		ResidentFrame.Dim,
		ResidentFrame.Stride,
		TimeStamp,
		FrameDuration);

	LastPresentedFrame = ResidentFrame.FrameIndex;
	OutSample = Sample;
	return true;
}

bool FDwabMediaPlayer::IsInitialized() const
{
	return State != EMediaState::Closed &&
		State != EMediaState::Error &&
		((bUsingExternalStream && ExternalStream && ExternalStream->IsOpen()) || Cache.IsOpen());
}

FFrameRate FDwabMediaPlayer::ActiveFrameRate() const
{
	return bUsingExternalStream && ExternalStream ? ExternalStream->GetFrameRate() : Cache.GetFrameRate();
}

FIntPoint FDwabMediaPlayer::ActiveDim() const
{
	return bUsingExternalStream && ExternalStream ? ExternalStream->GetDim() : Cache.GetDim();
}

int32 FDwabMediaPlayer::ActiveFrameCount() const
{
	return bUsingExternalStream && ExternalStream ? ExternalStream->GetFrameCount() : Cache.GetFrameCount();
}

FTimespan FDwabMediaPlayer::ActiveDuration() const
{
	return bUsingExternalStream && ExternalStream ? ExternalStream->GetDuration() : Cache.GetDuration();
}

#undef LOCTEXT_NAMESPACE
