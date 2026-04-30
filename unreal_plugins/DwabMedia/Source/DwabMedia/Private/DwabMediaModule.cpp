#include "DwabMediaPlayer.h"
#include "DwabMediaSource.h"

#include "IMediaModule.h"
#include "IMediaOptions.h"
#include "IMediaPlayerFactory.h"
#include "MediaSource.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"

#define LOCTEXT_NAMESPACE "FDwabMediaModule"

DEFINE_LOG_CATEGORY_STATIC(LogDwabMediaFactory, Log, All);

class FDwabMediaModule final
	: public IModuleInterface
	, public IMediaPlayerFactory
{
public:
	virtual void StartupModule() override
	{
		UMediaSource::RegisterSpawnFromFileExtension(TEXT("exr"), FMediaSourceSpawnDelegate::CreateStatic(&FDwabMediaModule::SpawnMediaSourceForString));

		if (IMediaModule* MediaModule = FModuleManager::LoadModulePtr<IMediaModule>("Media"))
		{
			MediaModule->RegisterPlayerFactory(*this);
		}
	}

	virtual void ShutdownModule() override
	{
		if (IMediaModule* MediaModule = FModuleManager::GetModulePtr<IMediaModule>("Media"))
		{
			MediaModule->UnregisterPlayerFactory(*this);
		}

		UMediaSource::UnregisterSpawnFromFileExtension(TEXT("exr"));
	}

	virtual bool CanPlayUrl(const FString& Url, const IMediaOptions* Options, TArray<FText>* OutWarnings, TArray<FText>* OutErrors) const override
	{
		return GetPlayabilityConfidenceScore(Url, Options, OutWarnings, OutErrors) > 0;
	}

	virtual int32 GetPlayabilityConfidenceScore(const FString& Url, const IMediaOptions* Options, TArray<FText>* OutWarnings, TArray<FText>* OutErrors) const override
	{
		FString Scheme;
		FString Location;
		if (!Url.Split(TEXT("://"), &Scheme, &Location, ESearchCase::CaseSensitive))
		{
			return 0;
		}

		if (Scheme != TEXT("dwab"))
		{
			return 0;
		}

		return 100;
	}

	virtual TSharedPtr<IMediaPlayer, ESPMode::ThreadSafe> CreatePlayer(IMediaEventSink& EventSink) override
	{
		return MakeShared<FDwabMediaPlayer, ESPMode::ThreadSafe>(EventSink);
	}

	virtual FText GetDisplayName() const override
	{
		return LOCTEXT("MediaPlayerDisplayName", "DWAB EXR Sequence");
	}

	virtual FName GetPlayerName() const override
	{
		static FName PlayerName(TEXT("DwabMedia"));
		return PlayerName;
	}

	virtual FGuid GetPlayerPluginGUID() const override
	{
		static FGuid PlayerGuid(0xc9c61e6f, 0x47f84710, 0x97eaa02f, 0x6766d7c2);
		return PlayerGuid;
	}

	virtual const TArray<FString>& GetSupportedPlatforms() const override
	{
		static const TArray<FString> Platforms = { TEXT("Windows") };
		return Platforms;
	}

	virtual bool SupportsFeature(EMediaFeature Feature) const override
	{
		return Feature == EMediaFeature::VideoSamples || Feature == EMediaFeature::VideoTracks;
	}

private:
	static UMediaSource* SpawnMediaSourceForString(const FString& MediaPath, UObject* Outer)
	{
		UDwabMediaSource* Source = NewObject<UDwabMediaSource>(Outer, NAME_None, RF_Transactional);
		Source->SequencePath.Path = FPaths::GetPath(MediaPath);
		return Source;
	}
};

IMPLEMENT_MODULE(FDwabMediaModule, DwabMedia);

#undef LOCTEXT_NAMESPACE
