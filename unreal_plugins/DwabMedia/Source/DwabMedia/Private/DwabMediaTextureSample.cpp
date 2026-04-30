#include "DwabMediaTextureSample.h"

#include "RHICommandList.h"
#include "RHIUtilities.h"

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogDwabMediaTextureSample, Log, All);

void FDwabMediaTextureSample::Initialize(
	FTextureRHIRef InTexture,
	const FIntPoint& InDim,
	uint32 InStride,
	const FMediaTimeStamp& InTime,
	const FTimespan& InDuration)
{
	Texture = InTexture;
	Dim = InDim;
	Stride = InStride;
	Time = InTime;
	Duration = InDuration;
}

const void* FDwabMediaTextureSample::GetBuffer()
{
	return nullptr;
}

FIntPoint FDwabMediaTextureSample::GetDim() const
{
	return Dim;
}

FTimespan FDwabMediaTextureSample::GetDuration() const
{
	return Duration;
}

EMediaTextureSampleFormat FDwabMediaTextureSample::GetFormat() const
{
	return EMediaTextureSampleFormat::FloatRGBA;
}

FIntPoint FDwabMediaTextureSample::GetOutputDim() const
{
	return Dim;
}

uint32 FDwabMediaTextureSample::GetStride() const
{
	return Stride;
}

FMediaTimeStamp FDwabMediaTextureSample::GetTime() const
{
	return Time;
}

bool FDwabMediaTextureSample::IsCacheable() const
{
	// The sample points at a mutable sidecar ring texture. Do not let the media
	// facade retain it as if it were immutable CPU image data.
	return false;
}

bool FDwabMediaTextureSample::IsOutputSrgb() const
{
	return false;
}

bool FDwabMediaTextureSample::ShouldApplyColorConversion() const
{
	return false;
}

FRHITexture* FDwabMediaTextureSample::GetTexture() const
{
	return Texture.GetReference();
}

IMediaTextureSampleConverter* FDwabMediaTextureSample::GetMediaTextureSampleConverter()
{
	return this;
}

uint32 FDwabMediaTextureSample::GetConverterInfoFlags() const
{
	return IMediaTextureSampleConverter::ConverterInfoFlags_Default;
}

bool FDwabMediaTextureSample::Convert(FRHICommandListImmediate& RHICmdList, FTextureRHIRef& InDstTexture, const FConversionHints& Hints)
{
	(void)Hints;
	if (!Texture.IsValid())
	{
		static std::atomic<int32> FailedConvertLogs { 0 };
		const int32 Count = FailedConvertLogs.fetch_add(1);
		if (Count < 16)
		{
			UE_LOG(LogDwabMediaTextureSample, Warning, TEXT("DWAB media texture convert failed: null texture"));
		}
		return false;
	}
	if (!InDstTexture.IsValid())
	{
		static std::atomic<int32> FailedDstLogs { 0 };
		const int32 Count = FailedDstLogs.fetch_add(1);
		if (Count < 16)
		{
			UE_LOG(LogDwabMediaTextureSample, Warning, TEXT("DWAB media texture convert failed: null destination"));
		}
		return false;
	}

	FRHICopyTextureInfo CopyInfo;
	CopyInfo.Size = FIntVector(Dim.X, Dim.Y, 1);
	RHICmdList.CopyTexture(Texture, InDstTexture, CopyInfo);
	static std::atomic<int32> ConvertLogs { 0 };
	const int32 Count = ConvertLogs.fetch_add(1);
	if (Count < 16)
	{
		UE_LOG(LogDwabMediaTextureSample, Display, TEXT("DWAB media texture copy src=%dx%d dst=%dx%d format=%d output=%dx%d"),
			Texture->GetSizeX(),
			Texture->GetSizeY(),
			InDstTexture->GetSizeX(),
			InDstTexture->GetSizeY(),
			static_cast<int32>(Texture->GetFormat()),
			Dim.X,
			Dim.Y);
	}
	return true;
}
