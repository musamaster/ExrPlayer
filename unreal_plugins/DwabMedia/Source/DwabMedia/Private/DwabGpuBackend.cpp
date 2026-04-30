#include "DwabGpuBackend.h"

#include "Async/Async.h"
#include "HAL/PlatformProcess.h"
#include "HAL/ThreadSafeCounter.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "RHI.h"
#include "RHICommandList.h"
#include "RenderingThread.h"
#include "Templates/SharedPointer.h"
#include "Containers/Queue.h"

#if PLATFORM_WINDOWS
#include "ID3D11DynamicRHI.h"
#endif

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogDwabGpuBackend, Log, All);

namespace
{
struct FDwabNativeDecodedFrame
{
	int32 width = 0;
	int32 height = 0;
	double decode_ms = 0.0;
	uint16* rgba_half = nullptr;
	size_t rgba_half_count = 0;
	wchar_t* decoder_name = nullptr;
};

using FDwabDecodeFrameFn = int32 (*)(const wchar_t*, FDwabNativeDecodedFrame*, wchar_t*, int32);
using FDwabReleaseFrameFn = void (*)(FDwabNativeDecodedFrame*);
using FDwabPrepareFrameFn = int32 (*)(const wchar_t*, int32, void**, int32*, int32*, double*, wchar_t*, int32);
using FDwabReconstructPreparedFn = int32 (*)(void*, FDwabNativeDecodedFrame*, wchar_t*, int32);
using FDwabInitializeD3D11InteropFn = int32 (*)(void*, wchar_t*, int32);
using FDwabReconstructPreparedToD3D11TextureFn = int32 (*)(void*, void*, wchar_t*, int32);
using FDwabShutdownD3D11InteropFn = void (*)();
using FDwabReleasePreparedFn = void (*)(void*);

struct FDwabUploadPacket
{
	int32 FrameIndex = INDEX_NONE;
	int32 TargetSlot = INDEX_NONE;
	uint64 RequestEpoch = 0;
	uint64 RequestGeneration = 0;
	FIntPoint Dim = FIntPoint::ZeroValue;
	uint32 Stride = 0;
	TArray<uint16> Pixels;
	FTextureRHIRef ReuseTexture;
	FIntPoint ReuseDim = FIntPoint::ZeroValue;
};

struct FDwabPreparedPacket
{
	int32 FrameIndex = INDEX_NONE;
	int32 TargetSlot = INDEX_NONE;
	uint64 RequestEpoch = 0;
	uint64 RequestGeneration = 0;
	void* PreparedHandle = nullptr;
	FIntPoint Dim = FIntPoint::ZeroValue;
	double PrepareMs = 0.0;
	FTextureRHIRef ReuseTexture;
	FIntPoint ReuseDim = FIntPoint::ZeroValue;
};

struct FDwabDirectTexturePacket
{
	int32 FrameIndex = INDEX_NONE;
	int32 TargetSlot = INDEX_NONE;
	uint64 RequestEpoch = 0;
	uint64 RequestGeneration = 0;
	void* PreparedHandle = nullptr;
	FIntPoint Dim = FIntPoint::ZeroValue;
	FTextureRHIRef ReuseTexture;
	FIntPoint ReuseDim = FIntPoint::ZeroValue;
};

struct FDwabBackendSharedState : public TSharedFromThis<FDwabBackendSharedState, ESPMode::ThreadSafe>
{
	TQueue<FDwabGpuDecodeResult, EQueueMode::Mpsc> Completed;
	TQueue<FDwabPreparedPacket, EQueueMode::Mpsc> Prepared;
	FCriticalSection NativeCallMutex;
	FCriticalSection CudaInteropMutex;
	TArray<FTextureRHIRef> SlotTextures;
	FIntPoint SlotTextureDim = FIntPoint::ZeroValue;
	int32 CacheFrames = 0;
	FThreadSafeCounter RunningPrepareJobs;
	FThreadSafeCounter RunningGpuJobs;
	FThreadSafeCounter PreparedQueued;
	std::atomic<uint64> PrepareCount { 0 };
	std::atomic<uint64> PrepareMicros { 0 };
	std::atomic<uint64> DirectUploadCount { 0 };
	std::atomic<uint64> DirectUploadMicros { 0 };
	std::atomic<uint64> FallbackUploadCount { 0 };
	std::atomic<uint64> PreallocatedTextureSlots { 0 };
	std::atomic<bool> bClosed { false };
};

FString GetRepoRootFromPlugin()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("DwabMedia"));
	if (!Plugin.IsValid())
	{
		return FString();
	}

	return FPaths::ConvertRelativePathToFull(FPaths::Combine(Plugin->GetBaseDir(), TEXT(".."), TEXT("..")));
}

void AddRuntimeCandidate(TArray<FString>& Candidates, const FString& Path)
{
	if (!Path.IsEmpty())
	{
		Candidates.AddUnique(FPaths::ConvertRelativePathToFull(Path));
	}
}

TArray<FString> GetRuntimeDllCandidates()
{
	TArray<FString> Candidates;

	const FString EnvPath = FPlatformMisc::GetEnvironmentVariable(TEXT("DWAB_NATIVE_RUNTIME_DLL"));
	if (!EnvPath.IsEmpty())
	{
		AddRuntimeCandidate(Candidates, EnvPath);
	}

	const FString RepoRoot = GetRepoRootFromPlugin();
	AddRuntimeCandidate(Candidates, FPaths::Combine(RepoRoot, TEXT("build"), TEXT("dwab_native_runtime.dll")));

	if (const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("DwabMedia")); Plugin.IsValid())
	{
		AddRuntimeCandidate(Candidates, FPaths::Combine(Plugin->GetBaseDir(), TEXT("Binaries"), TEXT("Win64"), TEXT("dwab_native_runtime.dll")));
	}

	AddRuntimeCandidate(Candidates, FPaths::Combine(FPaths::ProjectDir(), TEXT("Binaries"), TEXT("Win64"), TEXT("dwab_native_runtime.dll")));
	AddRuntimeCandidate(Candidates, FPaths::Combine(FPaths::ProjectDir(), TEXT(".."), TEXT("build"), TEXT("dwab_native_runtime.dll")));
	AddRuntimeCandidate(Candidates, FPaths::Combine(FPlatformProcess::BaseDir(), TEXT("dwab_native_runtime.dll")));
	return Candidates;
}

bool UploadPacketToTexture(const TSharedRef<FDwabBackendSharedState, ESPMode::ThreadSafe>& State, const TSharedRef<FDwabUploadPacket, ESPMode::ThreadSafe>& Upload)
{
	if (State->bClosed.load() || Upload->Dim.X <= 0 || Upload->Dim.Y <= 0 || Upload->Pixels.IsEmpty())
	{
		return false;
	}

	ENQUEUE_RENDER_COMMAND(DwabMediaUploadFrame)(
		[State, Upload](FRHICommandListImmediate& RHICmdList)
		{
			FDwabGpuDecodeResult Result;
			Result.FrameIndex = Upload->FrameIndex;
			Result.TargetSlot = Upload->TargetSlot;
			Result.RequestEpoch = Upload->RequestEpoch;
			Result.RequestGeneration = Upload->RequestGeneration;
			Result.Dim = Upload->Dim;
			Result.Stride = Upload->Stride;

			if (!State->bClosed.load())
			{
				if (State->CacheFrames > 0 && State->SlotTextures.Num() != State->CacheFrames)
				{
					State->SlotTextures.SetNum(State->CacheFrames);
				}

				const bool bUseSlotPool = State->SlotTextures.IsValidIndex(Upload->TargetSlot);
				if (bUseSlotPool && State->SlotTextureDim != Upload->Dim)
				{
					for (FTextureRHIRef& SlotTexture : State->SlotTextures)
					{
						SlotTexture.SafeRelease();
					}
					State->SlotTextureDim = Upload->Dim;
					State->PreallocatedTextureSlots.store(0, std::memory_order_relaxed);
				}

				FTextureRHIRef Texture = bUseSlotPool ? State->SlotTextures[Upload->TargetSlot] : Upload->ReuseTexture;
				if (bUseSlotPool && !Texture.IsValid())
				{
					const FRHITextureCreateDesc Desc =
						FRHITextureCreateDesc::Create2D(TEXT("DwabMediaFrameSlot"), Upload->Dim.X, Upload->Dim.Y, PF_FloatRGBA)
						.SetFlags(ETextureCreateFlags::ShaderResource)
						.SetInitialState(ERHIAccess::SRVMask);

					for (FTextureRHIRef& SlotTexture : State->SlotTextures)
					{
						if (!SlotTexture.IsValid())
						{
							SlotTexture = RHICmdList.CreateTexture(Desc);
							State->PreallocatedTextureSlots.fetch_add(1, std::memory_order_relaxed);
						}
					}
					Texture = State->SlotTextures[Upload->TargetSlot];
				}
				else if (!Texture.IsValid() || Upload->ReuseDim != Upload->Dim)
				{
					const FRHITextureCreateDesc Desc =
						FRHITextureCreateDesc::Create2D(TEXT("DwabMediaFrameSlot"), Upload->Dim.X, Upload->Dim.Y, PF_FloatRGBA)
						.SetFlags(ETextureCreateFlags::ShaderResource)
						.SetInitialState(ERHIAccess::SRVMask);
					Texture = RHICmdList.CreateTexture(Desc);
				}

				if (bUseSlotPool && Texture.IsValid())
				{
					State->SlotTextures[Upload->TargetSlot] = Texture;
				}
				if (Texture.IsValid())
				{
					const FUpdateTextureRegion2D Region(0, 0, 0, 0, Upload->Dim.X, Upload->Dim.Y);
					RHICmdList.UpdateTexture2D(Texture.GetReference(), 0, Region, Upload->Stride, reinterpret_cast<const uint8*>(Upload->Pixels.GetData()));
					Result.Texture = Texture;
					Result.bSucceeded = true;
					State->FallbackUploadCount.fetch_add(1, std::memory_order_relaxed);
				}
				else
				{
					Result.Error = TEXT("Failed to create DWAB media RHI texture.");
				}
			}
			else
			{
				Result.Error = TEXT("DWAB backend closed before upload completed.");
			}

			State->Completed.Enqueue(MoveTemp(Result));
			State->RunningGpuJobs.Decrement();
		});

	return true;
}

bool IsDirectD3D11InteropEnabled()
{
	const FString Value = FPlatformMisc::GetEnvironmentVariable(TEXT("DWAB_ENABLE_DIRECT_D3D11"));
	return Value == TEXT("1") || Value.Equals(TEXT("true"), ESearchCase::IgnoreCase);
}

bool CanUseDirectD3D11TexturePath()
{
#if PLATFORM_WINDOWS
	return IsDirectD3D11InteropEnabled() &&
		GDynamicRHI != nullptr &&
		GDynamicRHI->GetInterfaceType() == ERHIInterfaceType::D3D11;
#else
	return false;
#endif
}

FCriticalSection& GetD3D11CudaInteropLock()
{
	static FCriticalSection Lock;
	return Lock;
}

bool UploadPreparedToD3D11Texture(
	const TSharedRef<FDwabBackendSharedState, ESPMode::ThreadSafe>& State,
	const TSharedRef<FDwabDirectTexturePacket, ESPMode::ThreadSafe>& Upload,
	FDwabInitializeD3D11InteropFn InitializeD3D11Interop,
	FDwabReconstructPreparedToD3D11TextureFn ReconstructToD3D11,
	FDwabReleasePreparedFn ReleasePreparedFn)
{
	if (State->bClosed.load() || !Upload->PreparedHandle || Upload->Dim.X <= 0 || Upload->Dim.Y <= 0 || !InitializeD3D11Interop || !ReconstructToD3D11 || !ReleasePreparedFn)
	{
		return false;
	}

	ENQUEUE_RENDER_COMMAND(DwabMediaDirectCudaUploadFrame)(
		[State, Upload, InitializeD3D11Interop, ReconstructToD3D11, ReleasePreparedFn](FRHICommandListImmediate& RHICmdList)
		{
			auto CompleteFailure = [State, Upload, ReleasePreparedFn](const FString& Error)
			{
				FDwabGpuDecodeResult Result;
				Result.FrameIndex = Upload->FrameIndex;
				Result.TargetSlot = Upload->TargetSlot;
				Result.RequestEpoch = Upload->RequestEpoch;
				Result.RequestGeneration = Upload->RequestGeneration;
				Result.Dim = Upload->Dim;
				Result.Stride = static_cast<uint32>(Upload->Dim.X * 4 * sizeof(uint16));
				Result.bSucceeded = false;
				Result.Error = Error;
				if (Upload->PreparedHandle && ReleasePreparedFn)
				{
					FScopeLock NativeLock(&State->NativeCallMutex);
					ReleasePreparedFn(Upload->PreparedHandle);
				}
				State->Completed.Enqueue(MoveTemp(Result));
				State->RunningGpuJobs.Decrement();
			};

			if (State->bClosed.load())
			{
				CompleteFailure(TEXT("DWAB backend closed before direct CUDA upload completed."));
				return;
			}

#if PLATFORM_WINDOWS
			if (!CanUseDirectD3D11TexturePath())
			{
				CompleteFailure(TEXT("Direct CUDA texture path requires D3D11 RHI."));
				return;
			}

			FTextureRHIRef Texture;
			void* D3D11Device = nullptr;
			void* D3D11Resource = nullptr;
			{
				FScopeLock InteropLock(&GetD3D11CudaInteropLock());
				if (State->CacheFrames > 0 && State->SlotTextures.Num() != State->CacheFrames)
				{
					State->SlotTextures.SetNum(State->CacheFrames);
				}

				const bool bUseSlotPool = State->SlotTextures.IsValidIndex(Upload->TargetSlot);
				if (bUseSlotPool && State->SlotTextureDim != Upload->Dim)
				{
					for (FTextureRHIRef& SlotTexture : State->SlotTextures)
					{
						SlotTexture.SafeRelease();
					}
					State->SlotTextureDim = Upload->Dim;
					State->PreallocatedTextureSlots.store(0, std::memory_order_relaxed);
				}

				Texture = bUseSlotPool ? State->SlotTextures[Upload->TargetSlot] : Upload->ReuseTexture;
				if (!Texture.IsValid() || (!bUseSlotPool && Upload->ReuseDim != Upload->Dim))
				{
					const FRHITextureCreateDesc Desc =
						FRHITextureCreateDesc::Create2D(TEXT("DwabMediaFrameSlotDirect"), Upload->Dim.X, Upload->Dim.Y, PF_FloatRGBA)
						.SetFlags(ETextureCreateFlags::ShaderResource)
						.SetInitialState(ERHIAccess::SRVMask);
					Texture = RHICmdList.CreateTexture(Desc);
					if (bUseSlotPool && Texture.IsValid())
					{
						State->SlotTextures[Upload->TargetSlot] = Texture;
						State->PreallocatedTextureSlots.fetch_add(1, std::memory_order_relaxed);
					}
				}

				if (Texture.IsValid())
				{
					ID3D11DynamicRHI* D3DRHI = GetID3D11DynamicRHI();
					D3D11Device = D3DRHI ? static_cast<void*>(D3DRHI->RHIGetDevice()) : nullptr;
					D3D11Resource = D3DRHI ? static_cast<void*>(D3DRHI->RHIGetResource(Texture.GetReference())) : nullptr;
				}
			}

			if (!Texture.IsValid())
			{
				CompleteFailure(TEXT("Failed to create direct DWAB media RHI texture."));
				return;
			}

			if (!D3D11Device || !D3D11Resource)
			{
				CompleteFailure(TEXT("Could not get native D3D11 device or texture resource."));
				return;
			}

			const double StartSeconds = FPlatformTime::Seconds();
			FDwabGpuDecodeResult Result;
			Result.FrameIndex = Upload->FrameIndex;
			Result.TargetSlot = Upload->TargetSlot;
			Result.RequestEpoch = Upload->RequestEpoch;
			Result.RequestGeneration = Upload->RequestGeneration;
			Result.Dim = Upload->Dim;
			Result.Stride = static_cast<uint32>(Upload->Dim.X * 4 * sizeof(uint16));

			if (!State->bClosed.load())
			{
				wchar_t ErrorBuffer[2048] = {};
				bool bUploaded = false;
				{
					FScopeLock InteropLock(&GetD3D11CudaInteropLock());
					const int32 bInteropReady = InitializeD3D11Interop(D3D11Device, ErrorBuffer, UE_ARRAY_COUNT(ErrorBuffer));
					if (bInteropReady)
					{
						bUploaded = ReconstructToD3D11(Upload->PreparedHandle, D3D11Resource, ErrorBuffer, UE_ARRAY_COUNT(ErrorBuffer)) != 0;
					}
					ReleasePreparedFn(Upload->PreparedHandle);
				}

				if (bUploaded)
				{
					Result.Texture = Texture;
					Result.bSucceeded = true;
					const uint64 ElapsedMicros = static_cast<uint64>((FPlatformTime::Seconds() - StartSeconds) * 1000000.0);
					State->DirectUploadMicros.fetch_add(ElapsedMicros, std::memory_order_relaxed);
					State->DirectUploadCount.fetch_add(1, std::memory_order_relaxed);
				}
				else
				{
					Result.Error = ErrorBuffer[0] ? FString(ErrorBuffer) : TEXT("Direct CUDA/D3D11 texture upload failed.");
				}
			}
			else
			{
				FScopeLock InteropLock(&GetD3D11CudaInteropLock());
				ReleasePreparedFn(Upload->PreparedHandle);
				Result.Error = TEXT("DWAB backend closed during direct CUDA upload.");
			}

			State->Completed.Enqueue(MoveTemp(Result));
			State->RunningGpuJobs.Decrement();
#else
			CompleteFailure(TEXT("Direct CUDA texture path requires Windows D3D11 RHI."));
#endif
		});

	return true;
}

class FDwabRuntimeGpuBackend final : public IDwabGpuBackend
{
public:
	virtual ~FDwabRuntimeGpuBackend() override
	{
		Close();
	}

	virtual bool Open(const FDwabGpuBackendOpenParams& Params, FString& OutError) override
	{
		(void)Params;
		Close();

		const TArray<FString> Candidates = GetRuntimeDllCandidates();
		for (const FString& Candidate : Candidates)
		{
			if (!FPaths::FileExists(Candidate))
			{
				continue;
			}

			const FString DllDir = FPaths::GetPath(Candidate);
			FPlatformProcess::PushDllDirectory(*DllDir);
			LibraryHandle = FPlatformProcess::GetDllHandle(*Candidate);
			FPlatformProcess::PopDllDirectory(*DllDir);
			if (!LibraryHandle)
			{
				continue;
			}

			DecodeFrame = reinterpret_cast<FDwabDecodeFrameFn>(FPlatformProcess::GetDllExport(LibraryHandle, TEXT("dwab_decode_frame_rgba_half")));
			ReleaseFrame = reinterpret_cast<FDwabReleaseFrameFn>(FPlatformProcess::GetDllExport(LibraryHandle, TEXT("dwab_release_frame")));
			PrepareFrame = reinterpret_cast<FDwabPrepareFrameFn>(FPlatformProcess::GetDllExport(LibraryHandle, TEXT("dwab_prepare_frame_cuda_input")));
			ReconstructPrepared = reinterpret_cast<FDwabReconstructPreparedFn>(FPlatformProcess::GetDllExport(LibraryHandle, TEXT("dwab_reconstruct_prepared_rgba_half")));
			InitializeD3D11Interop = reinterpret_cast<FDwabInitializeD3D11InteropFn>(FPlatformProcess::GetDllExport(LibraryHandle, TEXT("dwab_initialize_d3d11_interop")));
			ReconstructPreparedToD3D11 = reinterpret_cast<FDwabReconstructPreparedToD3D11TextureFn>(FPlatformProcess::GetDllExport(LibraryHandle, TEXT("dwab_reconstruct_prepared_to_d3d11_texture")));
			ShutdownD3D11Interop = reinterpret_cast<FDwabShutdownD3D11InteropFn>(FPlatformProcess::GetDllExport(LibraryHandle, TEXT("dwab_shutdown_d3d11_interop")));
			ReleasePrepared = reinterpret_cast<FDwabReleasePreparedFn>(FPlatformProcess::GetDllExport(LibraryHandle, TEXT("dwab_release_prepared_frame")));
			if (DecodeFrame && ReleaseFrame)
			{
				RuntimePath = Candidate;
				State = MakeShared<FDwabBackendSharedState, ESPMode::ThreadSafe>();
				State->CacheFrames = FMath::Max(0, Params.CacheFrames);
				if (State->CacheFrames > 0)
				{
					State->SlotTextures.SetNum(State->CacheFrames);
				}
				UE_LOG(LogDwabGpuBackend, Display, TEXT("Loaded DWAB native runtime: %s staged=%d directD3D11Exports=%d directD3D11OptIn=%d"), *RuntimePath, PrepareFrame && ReconstructPrepared && ReleasePrepared ? 1 : 0, InitializeD3D11Interop && ReconstructPreparedToD3D11 && ReleasePrepared ? 1 : 0, IsDirectD3D11InteropEnabled() ? 1 : 0);
				if (GDynamicRHI)
				{
					UE_LOG(LogDwabGpuBackend, Display, TEXT("DWAB media RHI: %s interface=%d directCUDAActive=%d"), GDynamicRHI->GetName(), static_cast<int32>(GDynamicRHI->GetInterfaceType()), CanUseDirectD3D11TexturePath() && InitializeD3D11Interop && ReconstructPreparedToD3D11 && ReleasePrepared ? 1 : 0);
				}
				return true;
			}

			FPlatformProcess::FreeDllHandle(LibraryHandle);
			LibraryHandle = nullptr;
			DecodeFrame = nullptr;
			ReleaseFrame = nullptr;
			PrepareFrame = nullptr;
			ReconstructPrepared = nullptr;
			InitializeD3D11Interop = nullptr;
			ReconstructPreparedToD3D11 = nullptr;
			ShutdownD3D11Interop = nullptr;
			ReleasePrepared = nullptr;
		}

		OutError = TEXT("Could not load dwab_native_runtime.dll. Run build_cuda_player.bat or set DWAB_NATIVE_RUNTIME_DLL.");
		return false;
	}

	virtual void Close() override
	{
		bool bJobsStillRunning = false;
		if (State.IsValid())
		{
			State->bClosed.store(true);
			FlushRenderingCommands();
			const double WaitStart = FPlatformTime::Seconds();
			while (State->RunningPrepareJobs.GetValue() > 0 || State->RunningGpuJobs.GetValue() > 0)
			{
				if (FPlatformTime::Seconds() - WaitStart > 0.25)
				{
					bJobsStillRunning = true;
					UE_LOG(LogDwabGpuBackend, Warning, TEXT("DWAB backend close continuing with in-flight jobs prep=%d gpu=%d; runtime DLL will stay loaded until process exit."),
						State->RunningPrepareJobs.GetValue(),
						State->RunningGpuJobs.GetValue());
					break;
				}
				FPlatformProcess::Sleep(0.001f);
			}
			FDwabGpuDecodeResult Ignored;
			while (State->Completed.Dequeue(Ignored))
			{
			}
			FDwabPreparedPacket Prepared;
			while (State->Prepared.Dequeue(Prepared))
			{
				if (Prepared.PreparedHandle && ReleasePrepared)
				{
					FScopeLock NativeLock(&State->NativeCallMutex);
					ReleasePrepared(Prepared.PreparedHandle);
				}
				State->PreparedQueued.Decrement();
			}
			State.Reset();
		}

		{
			FScopeLock Lock(&Mutex);
			PendingRequests.Reset();
			ActiveFrames.Reset();
		}

		if (LibraryHandle && !bJobsStillRunning)
		{
			if (ShutdownD3D11Interop)
			{
				ShutdownD3D11Interop();
			}
			FPlatformProcess::FreeDllHandle(LibraryHandle);
			LibraryHandle = nullptr;
		}
		else if (bJobsStillRunning)
		{
			LibraryHandle = nullptr;
		}
		DecodeFrame = nullptr;
		ReleaseFrame = nullptr;
		PrepareFrame = nullptr;
		ReconstructPrepared = nullptr;
		InitializeD3D11Interop = nullptr;
		ReconstructPreparedToD3D11 = nullptr;
		ShutdownD3D11Interop = nullptr;
		ReleasePrepared = nullptr;
		RuntimePath.Empty();
	}

	virtual void Enqueue(const FDwabGpuDecodeRequest& Request) override
	{
		if (!State.IsValid() || State->bClosed.load() || Request.FrameIndex == INDEX_NONE)
		{
			return;
		}

		FScopeLock Lock(&Mutex);
		if (ActiveFrames.Contains(Request.FrameIndex))
		{
			for (FDwabGpuDecodeRequest& Pending : PendingRequests)
			{
				if (Pending.FrameIndex == Request.FrameIndex &&
					(Request.RequestGeneration > Pending.RequestGeneration ||
						(Request.RequestGeneration == Pending.RequestGeneration && Request.RequestPriority < Pending.RequestPriority)))
				{
					Pending.RequestEpoch = Request.RequestEpoch;
					Pending.RequestGeneration = Request.RequestGeneration;
					Pending.RequestPriority = Request.RequestPriority;
					Pending.TargetSlot = Request.TargetSlot;
					Pending.ReuseTexture = Request.ReuseTexture;
					Pending.ReuseDim = Request.ReuseDim;
				}
			}
			return;
		}

		ActiveFrames.Add(Request.FrameIndex);
		PendingRequests.Add(Request);
	}

	virtual void Tick(TArray<FDwabGpuDecodeResult>& OutCompleted, int32 MaxCompletions) override
	{
		if (!State.IsValid())
		{
			return;
		}

		FDwabGpuDecodeResult Completed;
		int32 CompletionCount = 0;
		while (CompletionCount < MaxCompletions && State->Completed.Dequeue(Completed))
		{
			{
				FScopeLock Lock(&Mutex);
				ActiveFrames.Remove(Completed.FrameIndex);
			}
			OutCompleted.Add(MoveTemp(Completed));
			++CompletionCount;
		}

		const uint64 UploadCount = State->DirectUploadCount.load(std::memory_order_relaxed);
		const uint64 FallbackCount = State->FallbackUploadCount.load(std::memory_order_relaxed);
		const uint64 TotalUploadCount = UploadCount + FallbackCount;
		if (TotalUploadCount > 0 && TotalUploadCount % 30 == 0 && LastReportedUploadCount != TotalUploadCount)
		{
			LastReportedUploadCount = TotalUploadCount;
			const uint64 PrepareCount = State->PrepareCount.load(std::memory_order_relaxed);
			const double AvgPrepareMs = PrepareCount > 0
				? static_cast<double>(State->PrepareMicros.load(std::memory_order_relaxed)) / static_cast<double>(PrepareCount) / 1000.0
				: 0.0;
			const double AvgDirectMs = UploadCount > 0
				? static_cast<double>(State->DirectUploadMicros.load(std::memory_order_relaxed)) / static_cast<double>(UploadCount) / 1000.0
				: 0.0;
			UE_LOG(LogDwabGpuBackend, Display, TEXT("DWAB CUDA stats prepared=%llu avgPrepare=%.2fms directUploads=%llu avgDirect=%.2fms fallbackUploads=%llu pending=%d preparedQ=%d runningPrep=%d runningGpu=%d"),
				static_cast<unsigned long long>(PrepareCount),
				AvgPrepareMs,
				static_cast<unsigned long long>(UploadCount),
				AvgDirectMs,
				static_cast<unsigned long long>(FallbackCount),
				PendingRequests.Num(),
				State->PreparedQueued.GetValue(),
				State->RunningPrepareJobs.GetValue(),
				State->RunningGpuJobs.GetValue());
			if (State->PreallocatedTextureSlots.load(std::memory_order_relaxed) > 0)
			{
				UE_LOG(LogDwabGpuBackend, Display, TEXT("DWAB texture pool slots=%llu/%d dim=%dx%d"),
					static_cast<unsigned long long>(State->PreallocatedTextureSlots.load(std::memory_order_relaxed)),
					State->CacheFrames,
					State->SlotTextureDim.X,
					State->SlotTextureDim.Y);
			}
		}

		if (PrepareFrame && ReconstructPrepared && ReleasePrepared)
		{
			FDwabPreparedPacket Prepared;
			const int32 MaxGpuJobs = CanUseDirectD3D11TexturePath() ? 1 : 2;
			while (!State->bClosed.load() &&
				State->RunningGpuJobs.GetValue() < MaxGpuJobs &&
				State->Prepared.Dequeue(Prepared))
			{
				State->PreparedQueued.Decrement();
				LaunchReconstruct(Prepared);
			}
		}

		constexpr int32 MaxPrepareJobs = 4;
		constexpr int32 MaxPreparedQueue = 8;
		constexpr int32 MaxFallbackDecodeJobs = 1;
		const int32 MaxJobs = PrepareFrame && ReconstructPrepared && ReleasePrepared ? MaxPrepareJobs : MaxFallbackDecodeJobs;
		FThreadSafeCounter& Counter = PrepareFrame && ReconstructPrepared && ReleasePrepared ? State->RunningPrepareJobs : State->RunningGpuJobs;
		while (!State->bClosed.load() &&
			Counter.GetValue() < MaxJobs &&
			(!PrepareFrame || !ReconstructPrepared || !ReleasePrepared || State->PreparedQueued.GetValue() < MaxPreparedQueue))
		{
			FDwabGpuDecodeRequest Request;
			{
				FScopeLock Lock(&Mutex);
				if (PendingRequests.IsEmpty())
				{
					break;
				}

				int32 BestIndex = 0;
				for (int32 Index = 1; Index < PendingRequests.Num(); ++Index)
				{
					const FDwabGpuDecodeRequest& Candidate = PendingRequests[Index];
					const FDwabGpuDecodeRequest& Best = PendingRequests[BestIndex];
					if (Candidate.RequestGeneration > Best.RequestGeneration ||
						(Candidate.RequestGeneration == Best.RequestGeneration && Candidate.RequestPriority < Best.RequestPriority) ||
						(Candidate.RequestGeneration == Best.RequestGeneration && Candidate.RequestPriority == Best.RequestPriority && Candidate.RequestEpoch < Best.RequestEpoch))
					{
						BestIndex = Index;
					}
				}
				Request = PendingRequests[BestIndex];
				PendingRequests.RemoveAt(BestIndex, 1, EAllowShrinking::No);
			}

			if (PrepareFrame && ReconstructPrepared && ReleasePrepared)
			{
				LaunchPrepare(Request);
			}
			else
			{
				LaunchDecode(Request);
			}
		}
	}

	virtual FString GetDebugName() const override
	{
		return FString::Printf(TEXT("runtime:%s"), RuntimePath.IsEmpty() ? TEXT("unloaded") : *RuntimePath);
	}

private:
	void LaunchDecode(const FDwabGpuDecodeRequest& Request)
	{
		check(State.IsValid());
		State->RunningGpuJobs.Increment();

		const TSharedRef<FDwabBackendSharedState, ESPMode::ThreadSafe> SharedState = State.ToSharedRef();
		FDwabDecodeFrameFn Decode = DecodeFrame;
		FDwabReleaseFrameFn Release = ReleaseFrame;

		Async(EAsyncExecution::ThreadPool, [SharedState, Request, Decode, Release]
		{
			if (SharedState->bClosed.load() || !Decode || !Release)
			{
				SharedState->RunningGpuJobs.Decrement();
				return;
			}

			FDwabNativeDecodedFrame NativeFrame;
			wchar_t ErrorBuffer[2048] = {};
			int32 bDecoded = 0;
			{
				FScopeLock NativeLock(&SharedState->NativeCallMutex);
				bDecoded = Decode(*Request.Path, &NativeFrame, ErrorBuffer, UE_ARRAY_COUNT(ErrorBuffer));
			}
			if (!bDecoded)
			{
				FDwabGpuDecodeResult Result;
				Result.FrameIndex = Request.FrameIndex;
				Result.RequestEpoch = Request.RequestEpoch;
				Result.RequestGeneration = Request.RequestGeneration;
				Result.bSucceeded = false;
				Result.Error = ErrorBuffer[0] ? FString(ErrorBuffer) : TEXT("DWAB native runtime decode failed.");
				SharedState->Completed.Enqueue(MoveTemp(Result));
				SharedState->RunningGpuJobs.Decrement();
				return;
			}

			const int64 ExpectedValues = static_cast<int64>(NativeFrame.width) * static_cast<int64>(NativeFrame.height) * 4;
			if (NativeFrame.width <= 0 ||
				NativeFrame.height <= 0 ||
				!NativeFrame.rgba_half ||
				static_cast<int64>(NativeFrame.rgba_half_count) != ExpectedValues)
			{
				FDwabGpuDecodeResult Result;
				Result.FrameIndex = Request.FrameIndex;
				Result.RequestEpoch = Request.RequestEpoch;
				Result.RequestGeneration = Request.RequestGeneration;
				Result.bSucceeded = false;
				Result.Error = TEXT("DWAB native runtime returned invalid RGBA half data.");
				{
					FScopeLock NativeLock(&SharedState->NativeCallMutex);
					Release(&NativeFrame);
				}
				SharedState->Completed.Enqueue(MoveTemp(Result));
				SharedState->RunningGpuJobs.Decrement();
				return;
			}

			TSharedRef<FDwabUploadPacket, ESPMode::ThreadSafe> Upload = MakeShared<FDwabUploadPacket, ESPMode::ThreadSafe>();
			Upload->FrameIndex = Request.FrameIndex;
			Upload->TargetSlot = Request.TargetSlot;
			Upload->RequestEpoch = Request.RequestEpoch;
			Upload->RequestGeneration = Request.RequestGeneration;
			Upload->Dim = FIntPoint(NativeFrame.width, NativeFrame.height);
			Upload->Stride = static_cast<uint32>(NativeFrame.width * 4 * sizeof(uint16));
			Upload->ReuseTexture = Request.ReuseTexture;
			Upload->ReuseDim = Request.ReuseDim;
			Upload->Pixels.SetNumUninitialized(static_cast<int32>(NativeFrame.rgba_half_count));
			FMemory::Memcpy(Upload->Pixels.GetData(), NativeFrame.rgba_half, NativeFrame.rgba_half_count * sizeof(uint16));
			{
				FScopeLock NativeLock(&SharedState->NativeCallMutex);
				Release(&NativeFrame);
			}

			if (!UploadPacketToTexture(SharedState, Upload))
			{
				FDwabGpuDecodeResult Result;
				Result.FrameIndex = Request.FrameIndex;
				Result.RequestEpoch = Request.RequestEpoch;
				Result.RequestGeneration = Request.RequestGeneration;
				Result.bSucceeded = false;
				Result.Error = TEXT("DWAB backend rejected upload packet.");
				SharedState->Completed.Enqueue(MoveTemp(Result));
				SharedState->RunningGpuJobs.Decrement();
			}
		});
	}

	void LaunchPrepare(const FDwabGpuDecodeRequest& Request)
	{
		check(State.IsValid());
		State->RunningPrepareJobs.Increment();

		const TSharedRef<FDwabBackendSharedState, ESPMode::ThreadSafe> SharedState = State.ToSharedRef();
		FDwabPrepareFrameFn Prepare = PrepareFrame;
		FDwabReleasePreparedFn ReleasePreparedFn = ReleasePrepared;

		Async(EAsyncExecution::ThreadPool, [SharedState, Request, Prepare, ReleasePreparedFn]
		{
			if (SharedState->bClosed.load() || !Prepare)
			{
				SharedState->RunningPrepareJobs.Decrement();
				return;
			}

			void* PreparedHandle = nullptr;
			int32 Width = 0;
			int32 Height = 0;
			double PrepareMs = 0.0;
			wchar_t ErrorBuffer[2048] = {};
			const double StartSeconds = FPlatformTime::Seconds();
			const int32 bPrepared = Prepare(*Request.Path, 1, &PreparedHandle, &Width, &Height, &PrepareMs, ErrorBuffer, UE_ARRAY_COUNT(ErrorBuffer));
			const uint64 ElapsedMicros = static_cast<uint64>((FPlatformTime::Seconds() - StartSeconds) * 1000000.0);
			if (bPrepared && PreparedHandle)
			{
				SharedState->PrepareMicros.fetch_add(ElapsedMicros, std::memory_order_relaxed);
				SharedState->PrepareCount.fetch_add(1, std::memory_order_relaxed);
			}
			if (SharedState->bClosed.load())
			{
				if (PreparedHandle && ReleasePreparedFn)
				{
					ReleasePreparedFn(PreparedHandle);
				}
				SharedState->RunningPrepareJobs.Decrement();
				return;
			}
			if (!bPrepared || !PreparedHandle)
			{
				FDwabGpuDecodeResult Result;
				Result.FrameIndex = Request.FrameIndex;
				Result.RequestEpoch = Request.RequestEpoch;
				Result.RequestGeneration = Request.RequestGeneration;
				Result.bSucceeded = false;
				Result.Error = ErrorBuffer[0] ? FString(ErrorBuffer) : TEXT("DWAB native runtime prepare failed.");
				SharedState->Completed.Enqueue(MoveTemp(Result));
				SharedState->RunningPrepareJobs.Decrement();
				return;
			}

			FDwabPreparedPacket Prepared;
			Prepared.FrameIndex = Request.FrameIndex;
			Prepared.TargetSlot = Request.TargetSlot;
			Prepared.RequestEpoch = Request.RequestEpoch;
			Prepared.RequestGeneration = Request.RequestGeneration;
			Prepared.PreparedHandle = PreparedHandle;
			Prepared.Dim = FIntPoint(Width, Height);
			Prepared.PrepareMs = PrepareMs;
			Prepared.ReuseTexture = Request.ReuseTexture;
			Prepared.ReuseDim = Request.ReuseDim;
			SharedState->Prepared.Enqueue(MoveTemp(Prepared));
			SharedState->PreparedQueued.Increment();
			SharedState->RunningPrepareJobs.Decrement();
		});
	}

	void LaunchReconstruct(FDwabPreparedPacket Prepared)
	{
		check(State.IsValid());
		State->RunningGpuJobs.Increment();

		const TSharedRef<FDwabBackendSharedState, ESPMode::ThreadSafe> SharedState = State.ToSharedRef();
		if (InitializeD3D11Interop && ReconstructPreparedToD3D11 && ReleasePrepared && CanUseDirectD3D11TexturePath())
		{
			TSharedRef<FDwabDirectTexturePacket, ESPMode::ThreadSafe> Upload = MakeShared<FDwabDirectTexturePacket, ESPMode::ThreadSafe>();
			Upload->FrameIndex = Prepared.FrameIndex;
			Upload->TargetSlot = Prepared.TargetSlot;
			Upload->RequestEpoch = Prepared.RequestEpoch;
			Upload->RequestGeneration = Prepared.RequestGeneration;
			Upload->PreparedHandle = Prepared.PreparedHandle;
			Upload->Dim = Prepared.Dim;
			Upload->ReuseTexture = Prepared.ReuseTexture;
			Upload->ReuseDim = Prepared.ReuseDim;
			if (UploadPreparedToD3D11Texture(SharedState, Upload, InitializeD3D11Interop, ReconstructPreparedToD3D11, ReleasePrepared))
			{
				return;
			}
			UE_LOG(LogDwabGpuBackend, Warning, TEXT("Direct CUDA/D3D11 upload path rejected frame %d; falling back to CPU texture update."), Prepared.FrameIndex);
		}

		FDwabReconstructPreparedFn Reconstruct = ReconstructPrepared;
		FDwabReleasePreparedFn ReleasePreparedFn = ReleasePrepared;
		FDwabReleaseFrameFn Release = ReleaseFrame;

		Async(EAsyncExecution::ThreadPool, [SharedState, Prepared, Reconstruct, ReleasePreparedFn, Release]
		{
			if (SharedState->bClosed.load() || !Reconstruct || !ReleasePreparedFn || !Release)
			{
				if (Prepared.PreparedHandle && ReleasePreparedFn)
				{
					FScopeLock NativeLock(&SharedState->NativeCallMutex);
					ReleasePreparedFn(Prepared.PreparedHandle);
				}
				SharedState->RunningGpuJobs.Decrement();
				return;
			}

			FDwabNativeDecodedFrame NativeFrame;
			wchar_t ErrorBuffer[2048] = {};
			int32 bDecoded = 0;
			{
				FScopeLock NativeLock(&SharedState->NativeCallMutex);
				bDecoded = Reconstruct(Prepared.PreparedHandle, &NativeFrame, ErrorBuffer, UE_ARRAY_COUNT(ErrorBuffer));
				ReleasePreparedFn(Prepared.PreparedHandle);
			}

			if (!bDecoded)
			{
				FDwabGpuDecodeResult Result;
				Result.FrameIndex = Prepared.FrameIndex;
				Result.TargetSlot = Prepared.TargetSlot;
				Result.RequestEpoch = Prepared.RequestEpoch;
				Result.RequestGeneration = Prepared.RequestGeneration;
				Result.bSucceeded = false;
				Result.Error = ErrorBuffer[0] ? FString(ErrorBuffer) : TEXT("DWAB native runtime reconstruct failed.");
				SharedState->Completed.Enqueue(MoveTemp(Result));
				SharedState->RunningGpuJobs.Decrement();
				return;
			}

			const int64 ExpectedValues = static_cast<int64>(NativeFrame.width) * static_cast<int64>(NativeFrame.height) * 4;
			if (NativeFrame.width <= 0 ||
				NativeFrame.height <= 0 ||
				!NativeFrame.rgba_half ||
				static_cast<int64>(NativeFrame.rgba_half_count) != ExpectedValues)
			{
				FDwabGpuDecodeResult Result;
				Result.FrameIndex = Prepared.FrameIndex;
				Result.TargetSlot = Prepared.TargetSlot;
				Result.RequestEpoch = Prepared.RequestEpoch;
				Result.RequestGeneration = Prepared.RequestGeneration;
				Result.bSucceeded = false;
				Result.Error = TEXT("DWAB native runtime returned invalid prepared RGBA half data.");
				{
					FScopeLock NativeLock(&SharedState->NativeCallMutex);
					Release(&NativeFrame);
				}
				SharedState->Completed.Enqueue(MoveTemp(Result));
				SharedState->RunningGpuJobs.Decrement();
				return;
			}

			TSharedRef<FDwabUploadPacket, ESPMode::ThreadSafe> Upload = MakeShared<FDwabUploadPacket, ESPMode::ThreadSafe>();
			Upload->FrameIndex = Prepared.FrameIndex;
			Upload->TargetSlot = Prepared.TargetSlot;
			Upload->RequestEpoch = Prepared.RequestEpoch;
			Upload->RequestGeneration = Prepared.RequestGeneration;
			Upload->Dim = FIntPoint(NativeFrame.width, NativeFrame.height);
			Upload->Stride = static_cast<uint32>(NativeFrame.width * 4 * sizeof(uint16));
			Upload->ReuseTexture = Prepared.ReuseTexture;
			Upload->ReuseDim = Prepared.ReuseDim;
			Upload->Pixels.SetNumUninitialized(static_cast<int32>(NativeFrame.rgba_half_count));
			FMemory::Memcpy(Upload->Pixels.GetData(), NativeFrame.rgba_half, NativeFrame.rgba_half_count * sizeof(uint16));
			{
				FScopeLock NativeLock(&SharedState->NativeCallMutex);
				Release(&NativeFrame);
			}

			if (!UploadPacketToTexture(SharedState, Upload))
			{
				FDwabGpuDecodeResult Result;
				Result.FrameIndex = Prepared.FrameIndex;
				Result.TargetSlot = Prepared.TargetSlot;
				Result.RequestEpoch = Prepared.RequestEpoch;
				Result.RequestGeneration = Prepared.RequestGeneration;
				Result.bSucceeded = false;
				Result.Error = TEXT("DWAB backend rejected prepared upload packet.");
				SharedState->Completed.Enqueue(MoveTemp(Result));
				SharedState->RunningGpuJobs.Decrement();
			}
		});
	}

private:
	mutable FCriticalSection Mutex;
	TArray<FDwabGpuDecodeRequest> PendingRequests;
	TSet<int32> ActiveFrames;
	TSharedPtr<FDwabBackendSharedState, ESPMode::ThreadSafe> State;
	void* LibraryHandle = nullptr;
	FDwabDecodeFrameFn DecodeFrame = nullptr;
	FDwabReleaseFrameFn ReleaseFrame = nullptr;
	FDwabPrepareFrameFn PrepareFrame = nullptr;
	FDwabReconstructPreparedFn ReconstructPrepared = nullptr;
	FDwabInitializeD3D11InteropFn InitializeD3D11Interop = nullptr;
	FDwabReconstructPreparedToD3D11TextureFn ReconstructPreparedToD3D11 = nullptr;
	FDwabShutdownD3D11InteropFn ShutdownD3D11Interop = nullptr;
	FDwabReleasePreparedFn ReleasePrepared = nullptr;
	FString RuntimePath;
	uint64 LastReportedUploadCount = 0;
};
}

TUniquePtr<IDwabGpuBackend> CreateDwabGpuBackend()
{
	return MakeUnique<FDwabRuntimeGpuBackend>();
}
