#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <cstdio>
#include <cstdarg>
#include <filesystem>
#include <string>
#include <mutex>

#include "Console.hpp"

namespace GLLog
{
    inline std::string& LogPathStorage()
    {
        static std::string path;
        return path;
    }

    inline BOOL CALLBACK InitLogPathOnce(PINIT_ONCE, PVOID, PVOID*)
    {
        HMODULE hm = nullptr;
        GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&LogPathStorage),
            &hm
        );
        char buf[MAX_PATH]{};
        if (hm && GetModuleFileNameA(hm, buf, MAX_PATH))
        {
            LogPathStorage() = (std::filesystem::path(buf).parent_path() / "GLInternal.log").string();
        }
        else
        {
            char tempDir[MAX_PATH]{};
            DWORD n = GetTempPathA(MAX_PATH, tempDir);
            if (n > 0 && n < MAX_PATH)
                LogPathStorage() = std::string(tempDir) + "GLInternal.log";
            else
                LogPathStorage() = "GLInternal.log";
        }
        return TRUE;
    }

    inline std::string& GetLogPath()
    {
        static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
        InitOnceExecuteOnce(&once, InitLogPathOnce, nullptr, nullptr);
        return LogPathStorage();
    }

    inline std::mutex& GetFileMutex()
    {
        static std::mutex m;
        return m;
    }

    inline void Write(const char* fmt, ...)
    {
        char buf[4096];
        va_list args;
        va_start(args, fmt);
        int len = vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        if (len < 0)
            return;
        if (len >= static_cast<int>(sizeof(buf)))
            len = static_cast<int>(sizeof(buf)) - 1;
        std::string line(buf, static_cast<size_t>(len));

        {
            std::lock_guard<std::mutex> lock(GetFileMutex());
            FILE* f = nullptr;
            fopen_s(&f, GetLogPath().c_str(), "a");
            if (f)
            {
                fprintf(f, "%s\n", line.c_str());
                fclose(f);
            }
        }

        GLConsole::Create();
        GLConsole::Print(line);
    }

    inline void Clear()
    {
        std::lock_guard<std::mutex> lock(GetFileMutex());
        FILE* f = nullptr;
        fopen_s(&f, GetLogPath().c_str(), "w");
        if (f)
            fclose(f);
    }
}
