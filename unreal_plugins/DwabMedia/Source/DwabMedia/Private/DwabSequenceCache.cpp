#include "DwabSequenceCache.h"

#include "DwabGpuBackend.h"
#include "DwabMediaSource.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/Paths.h"

namespace
{
bool GetNumberAtEnd(const FString& Name, int32& OutNumber)
{
	int32 LastDigit = INDEX_NONE;
	for (int32 Index = Name.Len() - 1; Index >= 0; --Index)
	{
		if (FChar::IsDigit(Name[Index]))
		{
			LastDigit = Index;
			break;
		}
	}

	if (LastDigit == INDEX_NONE)
	{
		return false;
	}

	int32 FirstDigit = LastDigit;
	while (FirstDigit > 0 && FChar::IsDigit(Name[FirstDigit - 1]))
	{
		--FirstDigit;
	}

	OutNumber = FCString::Atoi(*Name.Mid(FirstDigit, LastDigit - FirstDigit + 1));
	return true;
}
}

FDwabSequenceCache::~FDwabSequenceCache()
{
	Close();
}

bool FDwabSequenceCache::Open(const FDwabSequenceOpenParams& InParams, FString& OutError)
{
	StopPumpThread();

	FScopeLock Lock(&CriticalSection);
	CloseLocked();

	if (InParams.SequencePath.IsEmpty() || !FPaths::DirectoryExists(InParams.SequencePath))
	{
		OutError = FString::Printf(TEXT("DWAB sequence folder does not exist: %s"), *InParams.SequencePath);
		return false;
	}

	TArray<FString> FoundFiles;
	IFileManager::Get().FindFiles(FoundFiles, *InParams.SequencePath, TEXT("*.exr"));
	if (FoundFiles.IsEmpty())
	{
		OutError = FString::Printf(TEXT("No EXR files found in DWAB sequence folder: %s"), *InParams.SequencePath);
		return false;
	}

	FoundFiles.Sort([](const FString& A, const FString& B)
	{
		int32 ANumber = 0;
		int32 BNumber = 0;
		const bool bAHasNumber = GetNumberAtEnd(A, ANumber);
		const bool bBHasNumber = GetNumberAtEnd(B, BNumber);
		if (bAHasNumber && bBHasNumber && ANumber != BNumber)
		{
			return ANumber < BNumber;
		}
		return A < B;
	});

	Params = InParams;
	// The standalone player proved that a compact 72-frame GPU window is the
	// stable sweet spot for this frame size. Larger UE media caches create many
	// heavyweight RHI resources and can destabilize CUDA/D3D interop.
	Params.CacheFrames = FMath::Clamp(Params.CacheFrames, 1, 72);
	Params.StartupCacheFrames = FMath::Clamp(Params.StartupCacheFrames, 1, Params.CacheFrames);
	FramePaths.Reserve(FoundFiles.Num());
	for (const FString& File : FoundFiles)
	{
		FramePaths.Add(FPaths::Combine(InParams.SequencePath, File));
	}

	// The actual plugin decoder will probe this from the first frame. Keep this
	// zero until the CUDA/RHI cache owns texture allocation.
	SequenceDim = FIntPoint::ZeroValue;
	Info = FString::Printf(
		TEXT("DWAB EXR Sequence\n    Path: %s\n    Frames: %d\n    Rate: %s\n    Cache Frames: %d"),
		*InParams.SequencePath,
		FramePaths.Num(),
		*InParams.FrameRate.ToPrettyText().ToString(),
		Params.CacheFrames);
	ResetStateTablesLocked();
	GpuBackend = CreateDwabGpuBackend();
	if (GpuBackend)
	{
		FDwabGpuBackendOpenParams BackendParams;
		BackendParams.SequenceDim = SequenceDim;
		BackendParams.CacheFrames = Params.CacheFrames;
		if (!GpuBackend->Open(BackendParams, OutError))
		{
			CloseLocked();
			return false;
		}
	}
	bOpen = true;
	CurrentFrame = 0;
	++RequestGeneration;
	const int32 InitialFramesToRequest = FMath::Min(Params.CacheFrames, FramePaths.Num());
	for (int32 Offset = 0; Offset < InitialFramesToRequest; ++Offset)
	{
		MarkRequestedLocked(Offset, Offset, RequestGeneration);
	}
	StartPumpThread();
	return true;
}

void FDwabSequenceCache::Close()
{
	StopPumpThread();

	FScopeLock BackendLock(&BackendCriticalSection);
	FScopeLock Lock(&CriticalSection);
	CloseLocked();
}

void FDwabSequenceCache::CloseLocked()
{
	if (TickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TickerHandle);
		TickerHandle.Reset();
	}
	FramePaths.Reset();
	FrameStates.Reset();
	FrameToSlot.Reset();
	SlotToFrame.Reset();
	SlotTextures.Reset();
	SlotDims.Reset();
	SlotStrides.Reset();
	RequestEpochs.Reset();
	RequestPriorities.Reset();
	RequestGenerations.Reset();
	if (GpuBackend)
	{
		GpuBackend->Close();
		GpuBackend.Reset();
	}
	SequenceDim = FIntPoint::ZeroValue;
	Info.Empty();
	CurrentFrame = INDEX_NONE;
	NextVictimSlot = 0;
	RequestEpoch = 0;
	RequestGeneration = 0;
	bOpen = false;
}

void FDwabSequenceCache::TickInput()
{
	TArray<FDwabGpuDecodeResult> Completed;
	TArray<FDwabGpuDecodeRequest> RequestsToSubmit;

	{
		FScopeLock BackendLock(&BackendCriticalSection);
		if (GpuBackend)
		{
			GpuBackend->Tick(Completed, 32);
		}
	}

	{
		FScopeLock Lock(&CriticalSection);
		if (!bOpen)
		{
			return;
		}
		for (const FDwabGpuDecodeResult& Result : Completed)
		{
			PublishResultLocked(Result);
		}

		int32 Submitted = 0;
		while (Submitted < 8)
		{
			int32 BestFrame = INDEX_NONE;
			uint64 BestGeneration = 0;
			int32 BestPriority = MAX_int32;
			uint64 BestEpoch = MAX_uint64;
			for (int32 FrameIndex = 0; FrameIndex < FrameStates.Num(); ++FrameIndex)
			{
				if (FrameStates[FrameIndex] != EFrameState::Requested)
				{
					continue;
				}

				const int32 Priority = RequestPriorities.IsValidIndex(FrameIndex) ? RequestPriorities[FrameIndex] : MAX_int32;
				const uint64 Generation = RequestGenerations.IsValidIndex(FrameIndex) ? RequestGenerations[FrameIndex] : 0;
				const uint64 Epoch = RequestEpochs.IsValidIndex(FrameIndex) ? RequestEpochs[FrameIndex] : 0;
				if (Generation > BestGeneration ||
					(Generation == BestGeneration && Priority < BestPriority) ||
					(Generation == BestGeneration && Priority == BestPriority && Epoch < BestEpoch))
				{
					BestFrame = FrameIndex;
					BestGeneration = Generation;
					BestPriority = Priority;
					BestEpoch = Epoch;
				}
			}

			if (BestFrame == INDEX_NONE)
			{
				break;
			}

			const int32 SlotIndex = AcquireSlotLocked(BestFrame);
			if (SlotIndex == INDEX_NONE)
			{
				FrameStates[BestFrame] = EFrameState::Failed;
				continue;
			}

			SlotToFrame[SlotIndex] = BestFrame;
			FrameToSlot[BestFrame] = SlotIndex;
			FrameStates[BestFrame] = EFrameState::Preparing;
			FDwabGpuDecodeRequest Request;
			Request.FrameIndex = BestFrame;
			Request.TargetSlot = SlotIndex;
			Request.Path = FramePaths[BestFrame];
			Request.RequestEpoch = RequestEpochs[BestFrame];
			Request.RequestGeneration = RequestGenerations.IsValidIndex(BestFrame) ? RequestGenerations[BestFrame] : 0;
			Request.RequestPriority = RequestPriorities.IsValidIndex(BestFrame) ? RequestPriorities[BestFrame] : MAX_int32;
			Request.ReuseTexture = SlotTextures[SlotIndex];
			Request.ReuseDim = SlotDims[SlotIndex];
			RequestsToSubmit.Add(MoveTemp(Request));
			++Submitted;
		}
	}

	if (!RequestsToSubmit.IsEmpty())
	{
		FScopeLock BackendLock(&BackendCriticalSection);
		if (GpuBackend)
		{
			for (const FDwabGpuDecodeRequest& Request : RequestsToSubmit)
			{
				GpuBackend->Enqueue(Request);
			}
		}
	}
}

void FDwabSequenceCache::RequestFrame(int32 FrameIndex)
{
	FScopeLock Lock(&CriticalSection);
	++RequestGeneration;
	MarkRequestedLocked(FrameIndex, 0, RequestGeneration);
}

void FDwabSequenceCache::RequestFrameWindow(int32 CenterFrame, int32 AheadFrames, int32 BehindFrames)
{
	FScopeLock Lock(&CriticalSection);
	const int32 WrappedCenter = WrapFrame(CenterFrame);
	if (WrappedCenter == INDEX_NONE)
	{
		return;
	}

	const bool bNewCenter = WrappedCenter != CurrentFrame;
	CurrentFrame = WrappedCenter;
	if (bNewCenter)
	{
		++RequestGeneration;
	}
	const uint64 WindowGeneration = RequestGeneration;
	MarkRequestedLocked(WrappedCenter, 0, WindowGeneration);

	for (int32 Offset = 1; Offset <= FMath::Max(0, AheadFrames); ++Offset)
	{
		MarkRequestedLocked(WrappedCenter + Offset, Offset, WindowGeneration);
	}

	// Backward frames are useful for interactive scrubbing, but they must never
	// outrank the forward playback window. Sequencer playback is forward-biased.
	const int32 BehindBasePriority = FMath::Max(0, AheadFrames) + 1;
	for (int32 Offset = 1; Offset <= FMath::Max(0, BehindFrames); ++Offset)
	{
		MarkRequestedLocked(WrappedCenter - Offset, BehindBasePriority + Offset, WindowGeneration);
	}
}

void FDwabSequenceCache::Seek(int32 FrameIndex)
{
	RequestFrameWindow(FrameIndex, Params.CacheFrames - 1, 0);
}

bool FDwabSequenceCache::IsOpen() const
{
	FScopeLock Lock(&CriticalSection);
	return bOpen;
}

bool FDwabSequenceCache::IsFrameResident(int32 FrameIndex) const
{
	FScopeLock Lock(&CriticalSection);
	const int32 Wrapped = WrapFrame(FrameIndex);
	return Wrapped != INDEX_NONE &&
		FrameStates.IsValidIndex(Wrapped) &&
		FrameStates[Wrapped] == EFrameState::Resident;
}

bool FDwabSequenceCache::GetResidentFrame(int32 FrameIndex, FDwabResidentFrame& OutFrame) const
{
	FScopeLock Lock(&CriticalSection);
	OutFrame = {};
	const int32 Wrapped = WrapFrame(FrameIndex);
	if (Wrapped == INDEX_NONE ||
		!FrameStates.IsValidIndex(Wrapped) ||
		FrameStates[Wrapped] != EFrameState::Resident)
	{
		return false;
	}

	const int32 SlotIndex = FrameToSlot.IsValidIndex(Wrapped) ? FrameToSlot[Wrapped] : INDEX_NONE;
	if (!SlotToFrame.IsValidIndex(SlotIndex) || SlotToFrame[SlotIndex] != Wrapped)
	{
		return false;
	}

	if (!SlotTextures[SlotIndex].IsValid())
	{
		return false;
	}

	// The RHI/CUDA bridge fills slot textures. This method stays as a pure O(1)
	// table lookup so presentation can never be coupled to decode.
	OutFrame.FrameIndex = Wrapped;
	OutFrame.Texture = SlotTextures[SlotIndex];
	OutFrame.Dim = SlotDims[SlotIndex];
	OutFrame.Stride = SlotStrides[SlotIndex];
	return true;
}

int32 FDwabSequenceCache::CountResidentForward(int32 StartFrame, int32 MaxFrames) const
{
	FScopeLock Lock(&CriticalSection);
	const int32 Start = WrapFrame(StartFrame);
	if (Start == INDEX_NONE || MaxFrames <= 0)
	{
		return 0;
	}

	int32 Count = 0;
	const int32 Limit = FMath::Min(MaxFrames, FramePaths.Num());
	for (int32 Offset = 0; Offset < Limit; ++Offset)
	{
		const int32 Frame = WrapFrame(Start + Offset);
		if (!FrameStates.IsValidIndex(Frame) || FrameStates[Frame] != EFrameState::Resident)
		{
			break;
		}
		++Count;
	}
	return Count;
}

FDwabSequenceCacheStats FDwabSequenceCache::GetStats() const
{
	FScopeLock Lock(&CriticalSection);
	FDwabSequenceCacheStats Stats;
	Stats.FrameCount = FramePaths.Num();
	Stats.CacheCapacity = SlotToFrame.Num();
	Stats.CurrentFrame = CurrentFrame;
	Stats.RequestEpoch = RequestEpoch;

	for (const EFrameState State : FrameStates)
	{
		switch (State)
		{
		case EFrameState::Requested:
		case EFrameState::Preparing:
		case EFrameState::Uploading:
			++Stats.RequestedFrames;
			break;
		case EFrameState::Resident:
			++Stats.ResidentFrames;
			break;
		case EFrameState::Failed:
			++Stats.FailedFrames;
			break;
		default:
			break;
		}
	}

	return Stats;
}

int32 FDwabSequenceCache::GetFrameCount() const
{
	FScopeLock Lock(&CriticalSection);
	return FramePaths.Num();
}

int32 FDwabSequenceCache::GetCacheCapacity() const
{
	FScopeLock Lock(&CriticalSection);
	return Params.CacheFrames;
}

FIntPoint FDwabSequenceCache::GetDim() const
{
	FScopeLock Lock(&CriticalSection);
	return SequenceDim;
}

FFrameRate FDwabSequenceCache::GetFrameRate() const
{
	FScopeLock Lock(&CriticalSection);
	return Params.FrameRate;
}

FTimespan FDwabSequenceCache::GetDuration() const
{
	FScopeLock Lock(&CriticalSection);
	if (!Params.FrameRate.IsValid() || Params.FrameRate.Numerator <= 0)
	{
		return FTimespan::Zero();
	}
	return FTimespan::FromSeconds(static_cast<double>(FramePaths.Num()) * Params.FrameRate.AsInterval());
}

FString FDwabSequenceCache::GetInfo() const
{
	FScopeLock Lock(&CriticalSection);
	return Info;
}

void FDwabSequenceCache::ResetStateTablesLocked()
{
	FrameStates.Init(EFrameState::Missing, FramePaths.Num());
	FrameToSlot.Init(INDEX_NONE, FramePaths.Num());
	SlotToFrame.Init(INDEX_NONE, Params.CacheFrames);
	SlotTextures.SetNum(Params.CacheFrames);
	SlotDims.Init(FIntPoint::ZeroValue, Params.CacheFrames);
	SlotStrides.Init(0, Params.CacheFrames);
	RequestEpochs.Init(0, FramePaths.Num());
	RequestPriorities.Init(MAX_int32, FramePaths.Num());
	RequestGenerations.Init(0, FramePaths.Num());
}

void FDwabSequenceCache::MarkRequestedLocked(int32 FrameIndex, int32 Priority, uint64 Generation)
{
	const int32 Wrapped = WrapFrame(FrameIndex);
	if (Wrapped == INDEX_NONE || !FrameStates.IsValidIndex(Wrapped))
	{
		return;
	}

	if (FrameStates[Wrapped] == EFrameState::Resident ||
		FrameStates[Wrapped] == EFrameState::Preparing ||
		FrameStates[Wrapped] == EFrameState::Uploading)
	{
		return;
	}

	++RequestEpoch;
	RequestEpochs[Wrapped] = RequestEpoch;
	if (RequestPriorities.IsValidIndex(Wrapped))
	{
		RequestPriorities[Wrapped] = FMath::Max(0, Priority);
	}
	if (RequestGenerations.IsValidIndex(Wrapped))
	{
		RequestGenerations[Wrapped] = Generation;
	}
	if (FrameStates[Wrapped] == EFrameState::Missing || FrameStates[Wrapped] == EFrameState::Failed)
	{
		FrameStates[Wrapped] = EFrameState::Requested;
	}
}

void FDwabSequenceCache::PublishResultLocked(const FDwabGpuDecodeResult& Result)
{
	const int32 FrameIndex = WrapFrame(Result.FrameIndex);
	if (FrameIndex == INDEX_NONE || !FrameStates.IsValidIndex(FrameIndex))
	{
		return;
	}

	const uint64 FrameGeneration = RequestGenerations.IsValidIndex(FrameIndex) ? RequestGenerations[FrameIndex] : 0;
	if (Result.RequestGeneration < FrameGeneration)
	{
		const int32 SlotIndex = FrameToSlot.IsValidIndex(FrameIndex) ? FrameToSlot[FrameIndex] : INDEX_NONE;
		if (SlotToFrame.IsValidIndex(SlotIndex) && SlotToFrame[SlotIndex] == FrameIndex)
		{
			SlotToFrame[SlotIndex] = INDEX_NONE;
			SlotTextures[SlotIndex] = nullptr;
			SlotDims[SlotIndex] = FIntPoint::ZeroValue;
			SlotStrides[SlotIndex] = 0;
		}
		if (FrameToSlot.IsValidIndex(FrameIndex))
		{
			FrameToSlot[FrameIndex] = INDEX_NONE;
		}
		FrameStates[FrameIndex] = EFrameState::Missing;
		return;
	}

	if (!Result.bSucceeded || !Result.Texture.IsValid())
	{
		const int32 SlotIndex = FrameToSlot.IsValidIndex(FrameIndex) ? FrameToSlot[FrameIndex] : INDEX_NONE;
		if (SlotToFrame.IsValidIndex(SlotIndex) && SlotToFrame[SlotIndex] == FrameIndex)
		{
			SlotToFrame[SlotIndex] = INDEX_NONE;
			SlotTextures[SlotIndex] = nullptr;
			SlotDims[SlotIndex] = FIntPoint::ZeroValue;
			SlotStrides[SlotIndex] = 0;
		}
		if (FrameToSlot.IsValidIndex(FrameIndex))
		{
			FrameToSlot[FrameIndex] = INDEX_NONE;
		}
		FrameStates[FrameIndex] = EFrameState::Failed;
		return;
	}

	if (Result.RequestEpoch != 0 &&
		RequestEpochs.IsValidIndex(FrameIndex) &&
		RequestEpochs[FrameIndex] > Result.RequestEpoch &&
		FrameStates[FrameIndex] == EFrameState::Requested)
	{
		return;
	}

	const int32 ExistingSlot = FrameToSlot.IsValidIndex(FrameIndex) ? FrameToSlot[FrameIndex] : INDEX_NONE;
	const int32 SlotIndex = SlotToFrame.IsValidIndex(Result.TargetSlot) && SlotToFrame[Result.TargetSlot] == FrameIndex
		? Result.TargetSlot
		: ExistingSlot;
	if (SlotIndex == INDEX_NONE)
	{
		FrameStates[FrameIndex] = EFrameState::Failed;
		return;
	}

	SlotToFrame[SlotIndex] = FrameIndex;
	SlotTextures[SlotIndex] = Result.Texture;
	SlotDims[SlotIndex] = Result.Dim;
	SlotStrides[SlotIndex] = Result.Stride;
	FrameToSlot[FrameIndex] = SlotIndex;
	FrameStates[FrameIndex] = EFrameState::Resident;
	if (SequenceDim == FIntPoint::ZeroValue)
	{
		SequenceDim = Result.Dim;
	}
}

int32 FDwabSequenceCache::AcquireSlotLocked(int32 FrameIndex)
{
	if (!SlotToFrame.Num())
	{
		return INDEX_NONE;
	}

	const int32 ExistingSlot = FrameToSlot.IsValidIndex(FrameIndex) ? FrameToSlot[FrameIndex] : INDEX_NONE;
	if (SlotToFrame.IsValidIndex(ExistingSlot))
	{
		return ExistingSlot;
	}

	for (int32 SlotIndex = 0; SlotIndex < SlotToFrame.Num(); ++SlotIndex)
	{
		if (SlotToFrame[SlotIndex] == INDEX_NONE)
		{
			return SlotIndex;
		}
	}

	for (int32 Attempts = 0; Attempts < SlotToFrame.Num(); ++Attempts)
	{
		const int32 SlotIndex = NextVictimSlot;
		NextVictimSlot = (NextVictimSlot + 1) % SlotToFrame.Num();
		const int32 VictimFrame = SlotToFrame[SlotIndex];
		if (VictimFrame == CurrentFrame)
		{
			continue;
		}

		if (FrameToSlot.IsValidIndex(VictimFrame))
		{
			FrameToSlot[VictimFrame] = INDEX_NONE;
		}
		if (FrameStates.IsValidIndex(VictimFrame))
		{
			FrameStates[VictimFrame] = EFrameState::Missing;
		}
		SlotToFrame[SlotIndex] = INDEX_NONE;
		SlotTextures[SlotIndex] = nullptr;
		SlotDims[SlotIndex] = FIntPoint::ZeroValue;
		SlotStrides[SlotIndex] = 0;
		return SlotIndex;
	}

	return INDEX_NONE;
}

int32 FDwabSequenceCache::WrapFrame(int32 FrameIndex) const
{
	const int32 TotalFrames = FramePaths.Num();
	if (TotalFrames <= 0)
	{
		return INDEX_NONE;
	}
	const int32 Wrapped = FrameIndex % TotalFrames;
	return Wrapped < 0 ? Wrapped + TotalFrames : Wrapped;
}

bool FDwabSequenceCache::TickCacheTicker(float DeltaTime)
{
	(void)DeltaTime;
	if (!IsOpen())
	{
		return false;
	}
	TickInput();
	return true;
}

uint32 FDwabSequenceCache::Run()
{
	while (!bPumpStop.load(std::memory_order_acquire))
	{
		TickInput();
		FPlatformProcess::Sleep(0.001f);
	}
	return 0;
}

void FDwabSequenceCache::Stop()
{
	bPumpStop.store(true, std::memory_order_release);
}

void FDwabSequenceCache::StartPumpThread()
{
	StopPumpThread();
	bPumpStop.store(false, std::memory_order_release);
	PumpThread = FRunnableThread::Create(this, TEXT("DwabSequenceCachePump"), 0, TPri_AboveNormal);
}

void FDwabSequenceCache::StopPumpThread()
{
	bPumpStop.store(true, std::memory_order_release);
	if (PumpThread)
	{
		PumpThread->WaitForCompletion();
		delete PumpThread;
		PumpThread = nullptr;
	}
}
