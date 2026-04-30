#include "dwab_stream_protocol.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

namespace
{
std::wstring NormalizeStreamName(const wchar_t* raw)
{
    std::wstring name = raw && raw[0] ? raw : L"Front";
    if (name.find(L'\\') == std::wstring::npos)
    {
        name = L"Local\\DwabStreamD3D12_v2_" + name;
    }
    return name;
}

const wchar_t* StateName(uint32_t state)
{
    switch (static_cast<dwab_stream::StreamState>(state))
    {
    case dwab_stream::StreamState::Starting: return L"starting";
    case dwab_stream::StreamState::Caching: return L"caching";
    case dwab_stream::StreamState::Playing: return L"playing";
    case dwab_stream::StreamState::Stopped: return L"stopped";
    case dwab_stream::StreamState::Error: return L"error";
    default: return L"unknown";
    }
}

int CountReadySlots(const dwab_stream::SharedState& shared)
{
    int ready = 0;
    const uint32_t slot_count = std::min<uint32_t>(shared.slot_count, dwab_stream::kMaxSlots);
    for (uint32_t i = 0; i < slot_count; ++i)
    {
        if (shared.slots[i].ready)
        {
            ++ready;
        }
    }
    return ready;
}

const wchar_t* FirstReadyTextureName(const dwab_stream::SharedState& shared)
{
    const uint32_t slot_count = std::min<uint32_t>(shared.slot_count, dwab_stream::kMaxSlots);
    for (uint32_t i = 0; i < slot_count; ++i)
    {
        if (shared.slots[i].ready && shared.slots[i].shared_texture_name[0])
        {
            return shared.slots[i].shared_texture_name;
        }
    }
    return L"";
}
}

int wmain(int argc, wchar_t** argv)
{
    const std::wstring stream_name = NormalizeStreamName(argc > 1 ? argv[1] : L"Front");
    const bool set_request = argc > 3 && std::wstring(argv[2]) == L"--request";
    const bool dump_slots = argc > 2 && std::wstring(argv[2]) == L"--slots";
    const int seconds = set_request || dump_slots ? 1 : (argc > 2 ? std::max(1, _wtoi(argv[2])) : 3);

    HANDLE mapping = OpenFileMappingW(set_request ? FILE_MAP_READ | FILE_MAP_WRITE : FILE_MAP_READ, FALSE, stream_name.c_str());
    if (!mapping)
    {
        std::wcerr << L"Unable to open DWAB stream mapping: " << stream_name
                   << L" error=" << GetLastError() << L"\n";
        return 2;
    }

    auto* shared = static_cast<const dwab_stream::SharedState*>(
        MapViewOfFile(mapping, set_request ? FILE_MAP_READ | FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, sizeof(dwab_stream::SharedState)));
    if (!shared)
    {
        std::wcerr << L"Unable to map DWAB stream view: " << stream_name
                   << L" error=" << GetLastError() << L"\n";
        CloseHandle(mapping);
        return 3;
    }

    if (set_request)
    {
        auto* writable = const_cast<dwab_stream::SharedState*>(shared);
        writable->requested_frame = _wtoi(argv[3]);
        ++writable->request_serial;
        std::wcout << L"requested=" << writable->requested_frame
                   << L" requestSerial=" << writable->request_serial << L"\n";
    }

    if (shared->magic != dwab_stream::kMagic || shared->version != dwab_stream::kVersion)
    {
        std::wcerr << L"DWAB stream protocol mismatch for " << stream_name
                   << L" magic=0x" << std::hex << shared->magic
                   << L" version=" << std::dec << shared->version << L"\n";
        UnmapViewOfFile(shared);
        CloseHandle(mapping);
        return 4;
    }

    std::wcout << L"stream=" << stream_name
               << L" sequence=\"" << shared->sequence_path << L"\""
               << L" size=" << shared->width << L"x" << shared->height
               << L" frames=" << shared->frame_count
               << L" slots=" << shared->slot_count << L"\n";

    for (int i = 0; i < seconds; ++i)
    {
        std::wcout << L"state=" << StateName(shared->state)
                   << L" current=" << shared->current_frame
                   << L" requested=" << shared->requested_frame
                   << L" resident=" << shared->resident_count
                   << L" readySlots=" << CountReadySlots(*shared)
                   << L" uploads=" << shared->uploads
                   << L" prepares=" << shared->prepares
                   << L" drops=" << shared->drops
                   << L" prepMs=" << shared->last_prepare_ms
                   << L" uploadMs=" << shared->last_upload_ms
                   << L" presentSerial=" << shared->present_serial
                   << L" requestSerial=" << shared->request_serial
                   << L" firstTexture=\"" << FirstReadyTextureName(*shared) << L"\""
                   << L"\n";
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    if (dump_slots)
    {
        const uint32_t slot_count = std::min<uint32_t>(shared->slot_count, dwab_stream::kMaxSlots);
        std::wcout << L"slots:";
        for (uint32_t slot = 0; slot < slot_count; ++slot)
        {
            const auto& state = shared->slots[slot];
            if (!state.ready)
                continue;
            std::wcout << L" [" << slot << L"->" << state.frame_index
                       << L" #" << state.upload_serial << L"]";
        }
        std::wcout << L"\n";
    }

    UnmapViewOfFile(shared);
    CloseHandle(mapping);
    return 0;
}
