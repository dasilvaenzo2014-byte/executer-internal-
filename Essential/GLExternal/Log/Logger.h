#pragma once

#include "../Includes.h"
#include <mutex>
#include <fstream>

// Lets a GUI host (GLInterface.exe, via P/Invoke when GLExternal.dll is loaded
// in-process) receive every log line live instead of only reading GLExternal.log or a
// console window. levelId: 0 = Debug, 1 = Error.
using GLExternalLogCallback = void(__stdcall*)(int levelId, const char* message);

inline GLExternalLogCallback& GLExternalLogCallbackSlot()
{
    static GLExternalLogCallback cb = nullptr;
    return cb;
}

inline void GLExternalSetLogCallback(GLExternalLogCallback cb)
{
    GLExternalLogCallbackSlot() = cb;
}

class CLogger
{
private:
    std::mutex Mutex;

    void Log(WORD color, const char* level, int levelId, const std::string& message)
    {
        std::lock_guard<std::mutex> lock(Mutex);
        SetConsoleTextAttribute(GetStdHandle(STD_OUTPUT_HANDLE), color);

        auto Time = std::chrono::system_clock::now();
        std::time_t ToTime = std::chrono::system_clock::to_time_t(Time);
        std::tm LocalTime{};
        localtime_s(&LocalTime, &ToTime);

        std::cout << "[" << std::put_time(&LocalTime, "%H:%M") << "] [" << level << "]: " << message << "\n\n";

        std::ofstream logFile("GLExternal.log", std::ios::app);
        if (logFile.is_open())
        {
            logFile << "[" << std::put_time(&LocalTime, "%H:%M:%S") << "] [" << level << "]: " << message << "\n";
        }

        if (auto cb = GLExternalLogCallbackSlot())
            cb(levelId, message.c_str());
    }

public:
    void Debug(std::string message)
    {
        Log(2 | FOREGROUND_INTENSITY, "DEBUG", 0, message);
    }

    void Error(std::string message)
    {
        Log(4 | FOREGROUND_INTENSITY, "ERROR", 1, message);
    }

	void WaitAndClose()
	{
		Debug("Closing in 10 seconds...");
		Sleep(10000);
        ExitProcess(0);
	}
};

static auto Logger = std::make_unique<CLogger>;