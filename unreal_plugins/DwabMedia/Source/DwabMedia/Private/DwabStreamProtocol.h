#pragma once

#include "CoreMinimal.h"

namespace DwabStreamProtocol
{
constexpr uint32 Magic = 0x42574144;
constexpr uint32 Version = 1;
constexpr uint32 MaxSlots = 1024;
constexpr uint32 ProtectedSlots = 4;
constexpr uint32 MaxPathChars = 520;
constexpr uint32 MaxNameChars = 64;

enum class EStreamState : uint32
{
	Starting = 0,
	Caching = 1,
	Playing = 2,
	Stopped = 3,
	Error = 4
};

enum class ETextureFormat : uint32
{
	Unknown = 0,
	Rgba16Float = 1,
	Bc6u = 2
};

struct FSlotState
{
	int32 FrameIndex = -1;
	uint32 bReady = 0;
	uint32 Reserved = 0;
	uint64 UploadSerial = 0;
	uint64 SharedTextureHandle = 0;
	wchar_t SharedTextureName[MaxNameChars] = {};
};

struct FSharedState
{
	uint32 StateMagic = Magic;
	uint32 StateVersion = Version;
	uint32 ByteSize = sizeof(FSharedState);
	uint32 SlotStructSize = sizeof(FSlotState);

	uint32 Width = 0;
	uint32 Height = 0;
	uint32 FrameCount = 0;
	uint32 SlotCount = 0;

	uint32 FpsNum = 60;
	uint32 FpsDen = 1;
	uint32 State = static_cast<uint32>(EStreamState::Starting);
	uint32 DirectGpuTextures = 0;

	uint64 Uploads = 0;
	uint64 Prepares = 0;
	uint64 Fallbacks = 0;
	uint64 Drops = 0;

	uint64 PresentSerial = 0;
	int32 CurrentFrame = 0;
	int32 ResidentCount = 0;
	int32 ActiveWindow = 0;
	int32 RequestedFrame = 0;
	uint32 RequestFlags = 0;
	uint64 RequestSerial = 0;
	uint32 TextureFormat = static_cast<uint32>(ETextureFormat::Unknown);
	uint32 CompressionFlags = 0;
	int32 ProtectedSlotsForPlayback[ProtectedSlots] = { -1, -1, -1, -1 };

	double LastPrepareMs = 0.0;
	double LastUploadMs = 0.0;

	wchar_t StreamName[MaxNameChars] = {};
	wchar_t SequencePath[MaxPathChars] = {};

	FSlotState Slots[MaxSlots] = {};
};
}
