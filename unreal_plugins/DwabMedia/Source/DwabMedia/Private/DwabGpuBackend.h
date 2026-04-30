#pragma once

#include "CoreMinimal.h"
#include "RHIResources.h"

struct FDwabGpuBackendOpenParams
{
	FIntPoint SequenceDim = FIntPoint::ZeroValue;
	int32 CacheFrames = 0;
};

struct FDwabGpuDecodeRequest
{
	int32 FrameIndex = INDEX_NONE;
	int32 TargetSlot = INDEX_NONE;
	FString Path;
	uint64 RequestEpoch = 0;
	uint64 RequestGeneration = 0;
	int32 RequestPriority = MAX_int32;
	FTextureRHIRef ReuseTexture;
	FIntPoint ReuseDim = FIntPoint::ZeroValue;
};

struct FDwabGpuDecodeResult
{
	int32 FrameIndex = INDEX_NONE;
	int32 TargetSlot = INDEX_NONE;
	uint64 RequestEpoch = 0;
	uint64 RequestGeneration = 0;
	FTextureRHIRef Texture;
	FIntPoint Dim = FIntPoint::ZeroValue;
	uint32 Stride = 0;
	bool bSucceeded = false;
	FString Error;
};

class IDwabGpuBackend
{
public:
	virtual ~IDwabGpuBackend() = default;

	virtual bool Open(const FDwabGpuBackendOpenParams& Params, FString& OutError) = 0;
	virtual void Close() = 0;
	virtual void Enqueue(const FDwabGpuDecodeRequest& Request) = 0;
	virtual void Tick(TArray<FDwabGpuDecodeResult>& OutCompleted, int32 MaxCompletions) = 0;
	virtual FString GetDebugName() const = 0;
};

TUniquePtr<IDwabGpuBackend> CreateDwabGpuBackend();
