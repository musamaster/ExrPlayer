#include "DwabMediaSource.h"

#include "Misc/Paths.h"

FString UDwabMediaSource::GetUrl() const
{
	return FString::Printf(TEXT("dwab://%s"), *SequencePath.Path);
}

bool UDwabMediaSource::Validate() const
{
	return !SequencePath.Path.IsEmpty() && FPaths::DirectoryExists(SequencePath.Path);
}

bool UDwabMediaSource::GetMediaOption(const FName& Key, bool DefaultValue) const
{
	if (Key == DwabMediaOption::Loop)
	{
		return bLoop;
	}
	return DefaultValue;
}

int64 UDwabMediaSource::GetMediaOption(const FName& Key, int64 DefaultValue) const
{
	if (Key == DwabMediaOption::FrameRateNumerator)
	{
		return FrameRateOverride.Numerator;
	}
	if (Key == DwabMediaOption::FrameRateDenominator)
	{
		return FrameRateOverride.Denominator;
	}
	if (Key == DwabMediaOption::CacheFrames)
	{
		return CacheFrames;
	}
	if (Key == DwabMediaOption::StartupCacheFrames)
	{
		return StartupCacheFrames;
	}
	if (Key == DwabMediaOption::SyncMode)
	{
		return static_cast<int64>(SyncMode);
	}
	return DefaultValue;
}

FString UDwabMediaSource::GetMediaOption(const FName& Key, const FString& DefaultValue) const
{
	if (Key == DwabMediaOption::SequencePath)
	{
		return SequencePath.Path;
	}
	return DefaultValue;
}

bool UDwabMediaSource::HasMediaOption(const FName& Key) const
{
	return Key == DwabMediaOption::SequencePath ||
		Key == DwabMediaOption::FrameRateNumerator ||
		Key == DwabMediaOption::FrameRateDenominator ||
		Key == DwabMediaOption::CacheFrames ||
		Key == DwabMediaOption::StartupCacheFrames ||
		Key == DwabMediaOption::SyncMode ||
		Key == DwabMediaOption::Loop;
}
