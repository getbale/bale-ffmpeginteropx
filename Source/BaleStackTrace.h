#pragma once
#include "pch.h"
#include <cstdint>
#include <cwchar>

extern "C"
{
#include <libavutil/log.h>
}

// Bale diagnostics: logs the calling thread's stack as module+offset lines, so a Media Foundation
// callback (e.g. a source restart) can be traced to the component that drove it without symbols or
// ETW (neither is available on the Xbox). Only a module's file name is logged, never its path.
struct BaleStackTrace
{
    // Logs up to maxFrames frames (skipping this function) under a numeric tag.
    static void Log(const char* label, int tag, int maxFrames = 32)
    {
        void* frames[64] = {};
        if (maxFrames > 64) maxFrames = 64;
        USHORT count = CaptureStackBackTrace(1, static_cast<DWORD>(maxFrames), frames, nullptr);
        av_log(nullptr, AV_LOG_INFO, "Bale stack: %s %d frames=%u\n", label, tag, static_cast<unsigned>(count));
        for (USHORT i = 0; i < count; i++)
        {
            wchar_t name[MAX_PATH] = L"?";
            uint64_t offset = reinterpret_cast<uint64_t>(frames[i]);
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(frames[i], &info, sizeof(info)) && info.AllocationBase)
            {
                auto module = static_cast<HMODULE>(info.AllocationBase);
                wchar_t path[MAX_PATH] = {};
                if (GetModuleFileNameW(module, path, MAX_PATH))
                {
                    const wchar_t* base = wcsrchr(path, L'\\');
                    wcsncpy_s(name, base ? base + 1 : path, _TRUNCATE);
                }
                offset -= reinterpret_cast<uint64_t>(info.AllocationBase);
            }
            av_log(nullptr, AV_LOG_INFO, "Bale stack: %s %d #%u %ls+0x%llx\n", label, tag, static_cast<unsigned>(i), name,
                static_cast<unsigned long long>(offset));
        }
    }
};
