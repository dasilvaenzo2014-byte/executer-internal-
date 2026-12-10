#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <string>

// Debug console window that pops up as soon as GLInternal.dll is injected,
// mirroring every GLLog::Write() call live (in addition to GLInternal.log) so
// errors are visible while testing without having to tail the log file.
namespace GLConsole
{
    inline std::mutex& GetMutex()
    {
        static std::mutex m;
        return m;
    }

    inline bool& CreatedFlag()
    {
        static bool created = false;
        return created;
    }

    inline bool IsCreated()
    {
        std::lock_guard<std::mutex> lock(GetMutex());
        return CreatedFlag();
    }

    // Idempotent: only the first call actually allocates anything.
    inline void Create()
    {
        std::lock_guard<std::mutex> lock(GetMutex());
        if (CreatedFlag())
            return;

        if (AllocConsole())
        {
            FILE* dummy = nullptr;
            freopen_s(&dummy, "CONOUT$", "w", stdout);
            freopen_s(&dummy, "CONOUT$", "w", stderr);
            freopen_s(&dummy, "CONIN$", "r", stdin);
            std::ios::sync_with_stdio(true);
            SetConsoleTitleA("GLInternal Debug Console");
            SetConsoleOutputCP(CP_UTF8);
        }
        // Even if AllocConsole() failed (e.g. a console is already attached), mark it
        // created so GLLog::Write() stops retrying it on every single line.
        CreatedFlag() = true;
    }

    inline void Destroy()
    {
        std::lock_guard<std::mutex> lock(GetMutex());
        if (!CreatedFlag())
            return;
        FreeConsole();
        CreatedFlag() = false;
    }

    // Heuristic only: GLLog::Write() callers don't pass a severity today, so this
    // just colors lines that look like a failure. Not a substitute for actually
    // reading GLInternal.log when you need to be sure.
    inline bool LooksLikeError(const std::string& line)
    {
        static const char* Markers[] = {
            "fail", "Fail", "error", "Error", "Exception", "exception",
            "Invalid", "invalid", "not found", "null state", "null!"
        };
        for (const char* marker : Markers)
            if (line.find(marker) != std::string::npos)
                return true;
        return false;
    }

    inline void Print(const std::string& line)
    {
        std::lock_guard<std::mutex> lock(GetMutex());
        if (!CreatedFlag())
            return;

        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        if (out == INVALID_HANDLE_VALUE || out == nullptr)
            return;

        const WORD Neutral = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
        const WORD ErrorColor = FOREGROUND_RED | FOREGROUND_INTENSITY;
        const WORD OkColor = FOREGROUND_GREEN | FOREGROUND_INTENSITY;

        SYSTEMTIME st{};
        GetLocalTime(&st);
        char ts[16];
        sprintf_s(ts, "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);

        SetConsoleTextAttribute(out, Neutral);
        std::cout << "[" << ts << "] ";
        SetConsoleTextAttribute(out, LooksLikeError(line) ? ErrorColor : OkColor);
        std::cout << line << "\n";
        SetConsoleTextAttribute(out, Neutral);
    }
}
