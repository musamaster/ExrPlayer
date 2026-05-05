#include "DwabExternalStreamReceiver.h"

#include "DwabStreamProtocol.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "RHI.h"

#if PLATFORM_WINDOWS
#include "ID3D12DynamicRHI.h"
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include <d3d12.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogDwabExternalStream, Log, All);

FDwabExternalStreamReceiver::~FDwabExternalStreamReceiver()
{
	Close();
}

bool FDwabExternalStreamReceiver::Open(const FString& SequencePath, FString& OutError)
{
	Close();

#if PLATFORM_WINDOWS
	if (!GDynamicRHI || GDynamicRHI->GetInterfaceType() != ERHIInterfaceType::D3D12)
	{
		OutError = TEXT("DWAB external stream receiver requires D3D12 RHI.");
		return false;
	}

	StreamName = MakeStreamName(SequencePath);
	bool bLaunchedProducer = false;
	if (!OpenSharedMapping(OutError))
	{
		UE_LOG(LogDwabExternalStream, Display, TEXT("DWAB stream %s unavailable, launching sidecar producer."), *StreamName);
		FString LaunchError;
		if (!StartExternalStreamer(SequencePath, LaunchError))
		{
			OutError = FString::Printf(TEXT("%s Producer launch failed: %s"), *OutError, *LaunchError);
			return false;
		}
		bLaunchedProducer = true;

		for (int32 Attempt = 0; Attempt < 80 && !OpenSharedMapping(OutError); ++Attempt)
		{
			FPlatformProcess::Sleep(0.125f);
		}
		if (!Shared)
		{
			OutError = FString::Printf(TEXT("Timed out waiting for DWAB stream mapping '%s' after producer launch. Last error: %s"), *StreamName, *OutError);
			return false;
		}
	}

	DwabStreamProtocol::FSharedState Snapshot;
	if (!ReadStableSnapshot(Snapshot, 1.0) ||
		Snapshot.StateMagic != DwabStreamProtocol::Magic ||
		Snapshot.StateVersion != DwabStreamProtocol::Version)
	{
		OutError = FString::Printf(TEXT("DWAB stream protocol mismatch for '%s'."), *StreamName);
		Close();
		return false;
	}

	const int32 SlotCount = FMath::Clamp<int32>(static_cast<int32>(Snapshot.SlotCount), 0, static_cast<int32>(DwabStreamProtocol::MaxSlots));
	ImportedSlots.SetNum(SlotCount);
	if (bLaunchedProducer)
	{
		RequestFrame(0);
		if (!WaitForFrameResident(0, 0.75))
		{
			UE_LOG(LogDwabExternalStream, Warning, TEXT("DWAB stream launched but frame 0 was not resident after short warmup: current=%d requested=%d resident=%d uploads=%llu"),
				Snapshot.CurrentFrame,
				Snapshot.RequestedFrame,
				Snapshot.ResidentCount,
				static_cast<unsigned long long>(Snapshot.Uploads));
		}
	}

	ReadStableSnapshot(Snapshot, 0.1);
	UE_LOG(LogDwabExternalStream, Display, TEXT("Opened DWAB external stream %s %ux%u frames=%u slots=%d"),
		*StreamName,
		Snapshot.Width,
		Snapshot.Height,
		Snapshot.FrameCount,
		SlotCount);
	return true;
#else
	OutError = TEXT("DWAB external stream receiver is Windows-only.");
	return false;
#endif
}

void FDwabExternalStreamReceiver::Close()
{
	FScopeLock Lock(&CriticalSection);
	ImportedSlots.Reset();
	LastTexture.SafeRelease();
	LastDim = FIntPoint::ZeroValue;
	LastStride = 0;
	LastFrame = INDEX_NONE;
	LastRequestedFrame = INDEX_NONE;
	SuccessfulSampleLogCount = 0;
	FailedSampleLogCount = 0;
#if PLATFORM_WINDOWS
	if (Shared)
	{
		UnmapViewOfFile(Shared);
		Shared = nullptr;
	}
	if (MappingHandle)
	{
		CloseHandle(MappingHandle);
		MappingHandle = nullptr;
	}
#else
	Shared = nullptr;
#endif
	if (bOwnsSidecarProcess && SidecarProcess.IsValid())
	{
		UE_LOG(LogDwabExternalStream, Display, TEXT("Stopping owned DWAB sidecar producer pid=%u"), SidecarProcessId);
		FPlatformProcess::TerminateProc(SidecarProcess, true);
		FPlatformProcess::CloseProc(SidecarProcess);
	}
	SidecarProcess.Reset();
	SidecarProcessId = 0;
	bOwnsSidecarProcess = false;
	StreamName.Reset();
}

bool FDwabExternalStreamReceiver::OpenSharedMapping(FString& OutError)
{
#if PLATFORM_WINDOWS
	if (Shared)
	{
		return true;
	}

	MappingHandle = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, false, *StreamName);
	if (!MappingHandle)
	{
		OutError = FString::Printf(TEXT("Unable to open DWAB stream mapping '%s'."), *StreamName);
		return false;
	}

	Shared = static_cast<DwabStreamProtocol::FSharedState*>(
		MapViewOfFile(MappingHandle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(DwabStreamProtocol::FSharedState)));
	if (!Shared)
	{
		OutError = FString::Printf(TEXT("Unable to map DWAB stream '%s'."), *StreamName);
		Close();
		return false;
	}
	return true;
#else
	OutError = TEXT("DWAB external stream receiver is Windows-only.");
	return false;
#endif
}

bool FDwabExternalStreamReceiver::StartExternalStreamer(const FString& SequencePath, FString& OutError)
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("DwabMedia"));
	const FString BaseDir = Plugin.IsValid()
		? Plugin->GetBaseDir()
		: FPaths::Combine(FPaths::ProjectPluginsDir(), TEXT("DwabMedia"));
	const FString ExePath = FPaths::Combine(BaseDir, TEXT("Binaries/Win64/dwab_d3d12_streamer.exe"));
	if (!FPaths::FileExists(ExePath))
	{
		OutError = FString::Printf(TEXT("Missing sidecar executable '%s'."), *ExePath);
		return false;
	}

	const FString Params = FString::Printf(
		TEXT("\"%s\" --serve --bc6u-normal --parent-pid %u"),
		*FPaths::ConvertRelativePathToFull(SequencePath),
		FPlatformProcess::GetCurrentProcessId());
	uint32 ProcessId = 0;
	FProcHandle Handle = FPlatformProcess::CreateProc(
		*ExePath,
		*Params,
		false,
		true,
		true,
		&ProcessId,
		0,
		*FPaths::GetPath(ExePath),
		nullptr,
		nullptr);
	if (!Handle.IsValid())
	{
		OutError = FString::Printf(TEXT("CreateProc failed for '%s'."), *ExePath);
		return false;
	}
	SidecarProcess = Handle;
	SidecarProcessId = ProcessId;
	bOwnsSidecarProcess = true;
	UE_LOG(LogDwabExternalStream, Display, TEXT("Started DWAB sidecar producer pid=%u exe=%s args=%s"), ProcessId, *ExePath, *Params);
	return true;
}

bool FDwabExternalStreamReceiver::WaitForFrameResident(int32 FrameIndex, double TimeoutSeconds)
{
	const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
	while (FPlatformTime::Seconds() < Deadline)
	{
		DwabStreamProtocol::FSharedState Snapshot;
		if (!ReadStableSnapshot(Snapshot, 0.05))
		{
			return false;
		}
		const int32 SlotCount = FMath::Min<int32>(ImportedSlots.Num(), static_cast<int32>(Snapshot.SlotCount));
		for (int32 SlotIndex = 0; SlotIndex < SlotCount; ++SlotIndex)
		{
			const auto& SlotState = Snapshot.Slots[SlotIndex];
			if (SlotState.bReady && SlotState.FrameIndex == FrameIndex)
			{
				return true;
			}
		}
		FPlatformProcess::Sleep(0.01f);
	}
	return false;
}

bool FDwabExternalStreamReceiver::IsOpen() const
{
	return Shared != nullptr;
}

void FDwabExternalStreamReceiver::RequestFrame(int32 FrameIndex)
{
	FScopeLock Lock(&CriticalSection);
	if (Shared && FrameIndex >= 0)
	{
		if (LastRequestedFrame == FrameIndex)
		{
			return;
		}
		Shared->RequestedFrame = FrameIndex;
		++Shared->RequestSerial;
		LastRequestedFrame = FrameIndex;
	}
}

bool FDwabExternalStreamReceiver::GetFrameTexture(int32 FrameIndex, FTextureRHIRef& OutTexture, FIntPoint& OutDim, uint32& OutStride)
{
	if (!Shared || FrameIndex < 0)
	{
		return false;
	}

	DwabStreamProtocol::FSharedState Snapshot;
	if (!ReadStableSnapshot(Snapshot))
	{
		return false;
	}

	FScopeLock Lock(&CriticalSection);
	const int32 SlotCount = FMath::Min<int32>(ImportedSlots.Num(), static_cast<int32>(Snapshot.SlotCount));
	int32 ExactSlot = INDEX_NONE;
	for (int32 SlotIndex = 0; SlotIndex < SlotCount; ++SlotIndex)
	{
		const auto& SlotState = Snapshot.Slots[SlotIndex];
		if (SlotState.bReady && SlotState.FrameIndex == FrameIndex)
		{
			ExactSlot = SlotIndex;
			break;
		}
	}

	if (ExactSlot != INDEX_NONE)
	{
		const auto& SlotState = Snapshot.Slots[ExactSlot];
		const FString TextureName(SlotState.SharedTextureName);
		if (!ImportedSlots[ExactSlot].Texture || ImportedSlots[ExactSlot].TextureName != TextureName)
		{
			FString Error;
			if (!ImportSlotTexture(ExactSlot, SlotState, Error))
			{
				if (FailedSampleLogCount < 32)
				{
					++FailedSampleLogCount;
					UE_LOG(LogDwabExternalStream, Warning, TEXT("DWAB stream slot %d import failed requested=%d slotFrame=%d ready=%u serial=%llu: %s"),
						ExactSlot,
						FrameIndex,
						SlotState.FrameIndex,
						SlotState.bReady,
						static_cast<unsigned long long>(SlotState.UploadSerial),
						*Error);
				}
				return false;
			}
		}

		OutTexture = ImportedSlots[ExactSlot].Texture;
		ImportedSlots[ExactSlot].LastImportSerial = SlotState.UploadSerial;
		OutDim = FIntPoint(static_cast<int32>(Snapshot.Width), static_cast<int32>(Snapshot.Height));
		OutStride = static_cast<uint32>(Snapshot.Width * 8u);
		LastTexture = OutTexture;
		LastDim = OutDim;
		LastStride = OutStride;
		LastFrame = FrameIndex;
		if (SuccessfulSampleLogCount < 8)
		{
			++SuccessfulSampleLogCount;
			UE_LOG(LogDwabExternalStream, Display, TEXT("DWAB sample texture requested=%d slot=%d slotFrame=%d dim=%dx%d texture=%dx%d format=%d"),
				FrameIndex,
				ExactSlot,
				SlotState.FrameIndex,
				OutDim.X,
				OutDim.Y,
				OutTexture.IsValid() ? OutTexture->GetSizeX() : 0,
				OutTexture.IsValid() ? OutTexture->GetSizeY() : 0,
				OutTexture.IsValid() ? static_cast<int32>(OutTexture->GetFormat()) : -1);
		}
		return OutTexture.IsValid();
	}

	if (FailedSampleLogCount < 16)
	{
		++FailedSampleLogCount;
		UE_LOG(LogDwabExternalStream, Warning, TEXT("DWAB sample unavailable requested=%d resident=%d uploads=%llu slotCount=%d"),
			FrameIndex,
			Snapshot.ResidentCount,
			static_cast<unsigned long long>(Snapshot.Uploads),
			SlotCount);
	}
	return false;
}

FFrameRate FDwabExternalStreamReceiver::GetFrameRate() const
{
	DwabStreamProtocol::FSharedState Snapshot;
	if (!ReadStableSnapshot(Snapshot))
	{
		return FFrameRate(60, 1);
	}
	return FFrameRate(FMath::Max<int32>(1, static_cast<int32>(Snapshot.FpsNum)), FMath::Max<int32>(1, static_cast<int32>(Snapshot.FpsDen)));
}

FTimespan FDwabExternalStreamReceiver::GetDuration() const
{
	const FFrameRate Rate = GetFrameRate();
	const int32 Frames = GetFrameCount();
	return Rate.IsValid() ? FTimespan::FromSeconds(static_cast<double>(Frames) * Rate.AsInterval()) : FTimespan::Zero();
}

FIntPoint FDwabExternalStreamReceiver::GetDim() const
{
	DwabStreamProtocol::FSharedState Snapshot;
	return ReadStableSnapshot(Snapshot) ? FIntPoint(static_cast<int32>(Snapshot.Width), static_cast<int32>(Snapshot.Height)) : FIntPoint::ZeroValue;
}

int32 FDwabExternalStreamReceiver::GetFrameCount() const
{
	DwabStreamProtocol::FSharedState Snapshot;
	return ReadStableSnapshot(Snapshot) ? static_cast<int32>(Snapshot.FrameCount) : 0;
}

FString FDwabExternalStreamReceiver::GetInfo() const
{
	DwabStreamProtocol::FSharedState Snapshot;
	if (!ReadStableSnapshot(Snapshot))
	{
		return TEXT("DWAB external stream closed");
	}
	return FString::Printf(TEXT("DWAB external stream\n    Name: %s\n    Frames: %d\n    Resident: %d/%u\n    D3D12 shared textures: %s"),
		*StreamName,
		GetFrameCount(),
		Snapshot.ResidentCount,
		Snapshot.ActiveWindow,
		Snapshot.DirectGpuTextures == 2 ? TEXT("yes") : TEXT("no"));
}

FString FDwabExternalStreamReceiver::GetStats() const
{
	DwabStreamProtocol::FSharedState Snapshot;
	if (!ReadStableSnapshot(Snapshot))
	{
		return TEXT("DWAB external stream closed");
	}
	return FString::Printf(TEXT("DWAB external current=%d requested=%d resident=%d/%d uploads=%llu prepares=%llu prepMs=%.2f uploadMs=%.2f presentSerial=%llu requestSerial=%llu state=%u"),
		Snapshot.CurrentFrame,
		Snapshot.RequestedFrame,
		Snapshot.ResidentCount,
		Snapshot.ActiveWindow,
		static_cast<unsigned long long>(Snapshot.Uploads),
		static_cast<unsigned long long>(Snapshot.Prepares),
		Snapshot.LastPrepareMs,
		Snapshot.LastUploadMs,
		static_cast<unsigned long long>(Snapshot.PresentSerial),
		static_cast<unsigned long long>(Snapshot.RequestSerial),
		Snapshot.State);
}

bool FDwabExternalStreamReceiver::ImportSlotTexture(int32 SlotIndex, const DwabStreamProtocol::FSlotState& SlotState, FString& OutError)
{
#if PLATFORM_WINDOWS
	if (SlotIndex < 0 || SlotIndex >= ImportedSlots.Num())
	{
		OutError = TEXT("Invalid DWAB stream slot.");
		return false;
	}
	if (!GDynamicRHI || GDynamicRHI->GetInterfaceType() != ERHIInterfaceType::D3D12)
	{
		OutError = TEXT("D3D12 RHI is not active.");
		return false;
	}

	const FString TextureName(SlotState.SharedTextureName);
	if (TextureName.IsEmpty())
	{
		OutError = TEXT("DWAB stream slot has no shared texture name.");
		return false;
	}

	ID3D12DynamicRHI* D3D12RHI = GetID3D12DynamicRHI();
	ID3D12Device* Device = D3D12RHI->RHIGetDevice(0);
	if (!Device)
	{
		OutError = TEXT("D3D12 device is unavailable.");
		return false;
	}

	HANDLE SharedHandle = nullptr;
	HRESULT Hr = Device->OpenSharedHandleByName(*TextureName, GENERIC_ALL, &SharedHandle);
	if (FAILED(Hr) || !SharedHandle)
	{
		OutError = FString::Printf(TEXT("OpenSharedHandleByName failed for '%s' hr=0x%08x."), *TextureName, static_cast<uint32>(Hr));
		return false;
	}

	Microsoft::WRL::ComPtr<ID3D12Resource> Resource;
	Hr = Device->OpenSharedHandle(SharedHandle, IID_PPV_ARGS(Resource.GetAddressOf()));
	CloseHandle(SharedHandle);
	if (FAILED(Hr) || !Resource)
	{
		OutError = FString::Printf(TEXT("OpenSharedHandle failed for '%s' hr=0x%08x."), *TextureName, static_cast<uint32>(Hr));
		return false;
	}

	const D3D12_RESOURCE_DESC ResourceDesc = Resource->GetDesc();
	const EPixelFormat PixelFormat = ResourceDesc.Format == DXGI_FORMAT_BC6H_UF16 ? PF_BC6H : PF_FloatRGBA;
	FTextureRHIRef Texture = D3D12RHI->RHICreateTexture2DFromResource(
		PixelFormat,
		TexCreate_ShaderResource,
		FClearValueBinding::None,
		Resource.Get());
	if (!Texture)
	{
		OutError = FString::Printf(TEXT("RHICreateTexture2DFromResource failed for '%s'."), *TextureName);
		return false;
	}

	FImportedSlot& Imported = ImportedSlots[SlotIndex];
	Imported.TextureName = TextureName;
	Imported.LastImportSerial = SlotState.UploadSerial;
	Imported.Texture = Texture;
	Imported.Resource = Resource;
	return true;
#else
	OutError = TEXT("Windows-only.");
	return false;
#endif
}

bool FDwabExternalStreamReceiver::ReadStableSnapshot(DwabStreamProtocol::FSharedState& OutSnapshot, double TimeoutSeconds) const
{
	if (!Shared)
	{
		return false;
	}

	const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
	do
	{
		const uint64 Before = Shared->PresentSerial;
		if ((Before & 1ull) == 0)
		{
			OutSnapshot = *Shared;
			FPlatformMisc::MemoryBarrier();
			const uint64 After = Shared->PresentSerial;
			if (Before == After && (After & 1ull) == 0)
			{
				return true;
			}
		}
		FPlatformProcess::SleepNoStats(0.0f);
	}
	while (FPlatformTime::Seconds() < Deadline);

	return false;
}

FString FDwabExternalStreamReceiver::MakeStreamName(const FString& SequencePath) const
{
	FString Leaf = FPaths::GetCleanFilename(FPaths::ConvertRelativePathToFull(SequencePath));
	if (Leaf.IsEmpty())
	{
		Leaf = FPaths::GetCleanFilename(SequencePath);
	}
	if (Leaf.IsEmpty())
	{
		Leaf = TEXT("default");
	}
	for (TCHAR& Ch : Leaf)
	{
		if (!FChar::IsAlnum(Ch))
		{
			Ch = TEXT('_');
		}
	}
	return FString::Printf(TEXT("Local\\DwabStreamD3D12_v2_%s"), *Leaf);
}
