#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "DwabGpuBackend.h"
#include "HAL/CriticalSection.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "Misc/FrameRate.h"
#include "RHIResources.h"
#include "Templates/UniquePtr.h"

#include <atomic>

enum class EDwabMediaSyncMode : uint8;
struct FDwabGpuDecodeResult;

struct FDwabSequenceOpenParams
{
	FString SequencePath;
	FFrameRate FrameRate = FFrameRate(60, 1);
	int32 CacheFrames = 72;
	int32 StartupCacheFrames = 72;
	bool bLoop = true;
	EDwabMediaSyncMode SyncMode;
};

struct FDwabResidentFrame
{
	int32 FrameIndex = INDEX_NONE;
	FTextureRHIRef Texture;
	FIntPoint Dim = FIntPoint::ZeroValue;
	uint32 Stride = 0;
};

struct FDwabSequenceCacheStats
{
	int32 FrameCount = 0;
	int32 CacheCapacity = 0;
	int32 ResidentFrames = 0;
	int32 RequestedFrames = 0;
	int32 FailedFrames = 0;
	int32 CurrentFrame = INDEX_NONE;
	uint64 RequestEpoch = 0;
};

class FDwabSequenceCache final : public FRunnable
{
public:
	~FDwabSequenceCache();

	bool Open(const FDwabSequenceOpenParams& InParams, FString& OutError);
	void Close();
	void TickInput();
	void RequestFrame(int32 FrameIndex);
	void RequestFrameWindow(int32 CenterFrame, int32 AheadFrames, int32 BehindFrames);
	void Seek(int32 FrameIndex);

	bool IsOpen() const;
	bool IsFrameResident(int32 FrameIndex) const;
	bool GetResidentFrame(int32 FrameIndex, FDwabResidentFrame& OutFrame) const;
	int32 CountResidentForward(int32 StartFrame, int32 MaxFrames) const;
	FDwabSequenceCacheStats GetStats() const;

	int32 GetFrameCount() const;
	int32 GetCacheCapacity() const;
	FIntPoint GetDim() const;
	FFrameRate GetFrameRate() const;
	FTimespan GetDuration() const;
	FString GetInfo() const;

	virtual uint32 Run() override;
	virtual void Stop() override;

private:
	enum class EFrameState : uint8
	{
		Missing,
		Requested,
		Preparing,
		Uploading,
		Resident,
		Failed
	};

	void CloseLocked();
	void ResetStateTablesLocked();
	void MarkRequestedLocked(int32 FrameIndex, int32 Priority, uint64 Generation);
	void PublishResultLocked(const FDwabGpuDecodeResult& Result);
	int32 AcquireSlotLocked(int32 FrameIndex);
	int32 WrapFrame(int32 FrameIndex) const;
	int32 TimeToFrame(const FTimespan& Time) const;
	bool TickCacheTicker(float DeltaTime);
	void StartPumpThread();
	void StopPumpThread();

private:
	mutable FCriticalSection CriticalSection;
	mutable FCriticalSection BackendCriticalSection;
	FDwabSequenceOpenParams Params;
	TArray<FString> FramePaths;
	TArray<EFrameState> FrameStates;
	TArray<int32> FrameToSlot;
	TArray<int32> SlotToFrame;
	TArray<FTextureRHIRef> SlotTextures;
	TArray<FIntPoint> SlotDims;
	TArray<uint32> SlotStrides;
	TArray<uint64> RequestEpochs;
	TArray<int32> RequestPriorities;
	TArray<uint64> RequestGenerations;
	TUniquePtr<IDwabGpuBackend> GpuBackend;
	FIntPoint SequenceDim = FIntPoint::ZeroValue;
	FString Info;
	int32 CurrentFrame = INDEX_NONE;
	int32 NextVictimSlot = 0;
	uint64 RequestEpoch = 0;
	uint64 RequestGeneration = 0;
	FTSTicker::FDelegateHandle TickerHandle;
	FRunnableThread* PumpThread = nullptr;
	std::atomic<bool> bPumpStop { false };
	bool bOpen = false;
};
