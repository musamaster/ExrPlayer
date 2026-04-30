#pragma once

#include "CoreMinimal.h"
#include "MediaSource.h"
#include "Misc/FrameRate.h"
#include "UObject/ObjectMacros.h"

#include "DwabMediaSource.generated.h"

UENUM(BlueprintType)
enum class EDwabMediaSyncMode : uint8
{
	SequencerLocked UMETA(DisplayName = "Sequencer Locked"),
	FrameLocked UMETA(DisplayName = "Frame Locked"),
	TimecodeLocked UMETA(DisplayName = "Timecode Locked"),
	FreeRun UMETA(DisplayName = "Free Run")
};

UCLASS(BlueprintType, hideCategories=(Platforms,Object))
class DWABMEDIA_API UDwabMediaSource : public UMediaSource
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DWAB")
	FDirectoryPath SequencePath;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DWAB")
	FFrameRate FrameRateOverride = FFrameRate(60, 1);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DWAB")
	int32 CacheFrames = 72;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DWAB")
	int32 StartupCacheFrames = 72;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DWAB")
	EDwabMediaSyncMode SyncMode = EDwabMediaSyncMode::SequencerLocked;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DWAB")
	bool bLoop = true;

public:
	virtual FString GetUrl() const override;
	virtual bool Validate() const override;

	virtual bool GetMediaOption(const FName& Key, bool DefaultValue) const override;
	virtual int64 GetMediaOption(const FName& Key, int64 DefaultValue) const override;
	virtual FString GetMediaOption(const FName& Key, const FString& DefaultValue) const override;
	virtual bool HasMediaOption(const FName& Key) const override;
};

namespace DwabMediaOption
{
	static const FName SequencePath(TEXT("SequencePath"));
	static const FName FrameRateNumerator(TEXT("FrameRateNumerator"));
	static const FName FrameRateDenominator(TEXT("FrameRateDenominator"));
	static const FName CacheFrames(TEXT("CacheFrames"));
	static const FName StartupCacheFrames(TEXT("StartupCacheFrames"));
	static const FName SyncMode(TEXT("SyncMode"));
	static const FName Loop(TEXT("Loop"));
}
