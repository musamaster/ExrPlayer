#pragma once

#include "CoreMinimal.h"
#include "DwabStreamProtocol.h"
#include "Misc/FrameRate.h"
#include "RHIResources.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

class FDwabExternalStreamReceiver
{
public:
	~FDwabExternalStreamReceiver();

	bool Open(const FString& SequencePath, FString& OutError);
	void Close();

	bool IsOpen() const;
	void RequestFrame(int32 FrameIndex);
	bool GetFrameTexture(int32 FrameIndex, FTextureRHIRef& OutTexture, FIntPoint& OutDim, uint32& OutStride);
	FFrameRate GetFrameRate() const;
	FTimespan GetDuration() const;
	FIntPoint GetDim() const;
	int32 GetFrameCount() const;
	FString GetInfo() const;
	FString GetStats() const;

private:
	struct FImportedSlot
	{
		FString TextureName;
		uint64 LastImportSerial = 0;
		FTextureRHIRef Texture;
#if PLATFORM_WINDOWS
		Microsoft::WRL::ComPtr<ID3D12Resource> Resource;
#endif
	};

	bool ImportSlotTexture(int32 SlotIndex, const DwabStreamProtocol::FSlotState& SlotState, FString& OutError);
	bool OpenSharedMapping(FString& OutError);
	bool StartExternalStreamer(const FString& SequencePath, FString& OutError);
	bool WaitForFrameResident(int32 FrameIndex, double TimeoutSeconds);
	bool ReadStableSnapshot(DwabStreamProtocol::FSharedState& OutSnapshot, double TimeoutSeconds = 0.002) const;
	FString MakeStreamName(const FString& SequencePath) const;

private:
	mutable FCriticalSection CriticalSection;
#if PLATFORM_WINDOWS
	HANDLE MappingHandle = nullptr;
#endif
	FProcHandle SidecarProcess;
	uint32 SidecarProcessId = 0;
	bool bOwnsSidecarProcess = false;
	DwabStreamProtocol::FSharedState* Shared = nullptr;
	TArray<FImportedSlot> ImportedSlots;
	FString StreamName;
	FTextureRHIRef LastTexture;
	FIntPoint LastDim = FIntPoint::ZeroValue;
	uint32 LastStride = 0;
	int32 LastFrame = INDEX_NONE;
	int32 LastRequestedFrame = INDEX_NONE;
	int32 SuccessfulSampleLogCount = 0;
	int32 FailedSampleLogCount = 0;
};
