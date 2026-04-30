#pragma once

#include "CoreMinimal.h"
#include "IMediaTextureSampleConverter.h"
#include "IMediaTextureSample.h"
#include "RHIResources.h"

class FDwabMediaTextureSample final
	: public IMediaTextureSample
	, public IMediaTextureSampleConverter
{
public:
	void Initialize(
		FTextureRHIRef InTexture,
		const FIntPoint& InDim,
		uint32 InStride,
		const FMediaTimeStamp& InTime,
		const FTimespan& InDuration);

	virtual const void* GetBuffer() override;
	virtual FIntPoint GetDim() const override;
	virtual FTimespan GetDuration() const override;
	virtual EMediaTextureSampleFormat GetFormat() const override;
	virtual FIntPoint GetOutputDim() const override;
	virtual uint32 GetStride() const override;
	virtual FMediaTimeStamp GetTime() const override;
	virtual bool IsCacheable() const override;
	virtual bool IsOutputSrgb() const override;
	virtual bool ShouldApplyColorConversion() const override;
	virtual FRHITexture* GetTexture() const override;
	virtual IMediaTextureSampleConverter* GetMediaTextureSampleConverter() override;

	virtual uint32 GetConverterInfoFlags() const override;
	virtual bool Convert(FRHICommandListImmediate& RHICmdList, FTextureRHIRef& InDstTexture, const FConversionHints& Hints) override;

private:
	FTextureRHIRef Texture;
	FIntPoint Dim = FIntPoint::ZeroValue;
	uint32 Stride = 0;
	FMediaTimeStamp Time;
	FTimespan Duration = FTimespan::Zero();
};
