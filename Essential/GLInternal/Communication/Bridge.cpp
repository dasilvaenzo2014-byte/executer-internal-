#include "HttpLibrary.h"
#include "Bridge.hpp"
#include "BridgeAuth.hpp"
#include "../Logger.hpp"
#include "../Roblox/Execution/Execution.hpp"

#include <Windows.h>
#include <sddl.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#pragma comment(lib, "advapi32.lib")

namespace Bridge
{
    static std::atomic<bool> g_Running{ false };
    static std::atomic<int> g_ActivePipeClients{ 0 };
    static std::mutex g_ServerMutex;
    static httplib::Server* g_Server = nullptr;
    static HANDLE g_StopEvent = nullptr;
    static std::thread g_HttpThread;
    static std::thread g_PipeThread;

    static void RunHttpServer()
    {
        httplib::Server server;
        {
            std::lock_guard<std::mutex> lock(g_ServerMutex);
            g_Server = &server;
        }

        auto handleExecute = [](const httplib::Request& req, httplib::Response& res)
        {
            if (int deny = BridgeAuth::CheckHttpRequest(req))
            {
                res.status = deny;
                res.set_content("Forbidden", "text/plain");
                return;
            }
            if (!req.body.empty())
            {
                Execution::QueueScript(req.body);
                res.status = 200;
                res.set_content("OK", "text/plain");
            }
            else
            {
                res.status = 400;
                res.set_content("Empty script", "text/plain");
            }
        };

        server.Post("/GLExecutor_ExecuteRequest", handleExecute);

        BridgeAuth::PublishToken();
        server.listen("127.0.0.1", 7646);
        BridgeAuth::RevokeToken();

        {
            std::lock_guard<std::mutex> lock(g_ServerMutex);
            g_Server = nullptr;
        }
    }

    static void HandlePipeClient(HANDLE pipe)
    {
        struct ActiveClientGuard
        {
            ActiveClientGuard() { g_ActivePipeClients.fetch_add(1); }
            ~ActiveClientGuard() { g_ActivePipeClients.fetch_sub(1); }
        } guard;

        HANDLE readEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (!readEvent)
        {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            return;
        }

        std::string script;
        char buffer[4096];

        while (g_Running.load())
        {
            ResetEvent(readEvent);
            OVERLAPPED ov{};
            ov.hEvent = readEvent;

            DWORD bytesRead = 0;
            BOOL ok = ReadFile(pipe, buffer, sizeof(buffer), &bytesRead, &ov);
            if (!ok)
            {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING)
                {
                    HANDLE waitHandles[2] = { g_StopEvent, readEvent };
                    DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 5000);
                    if (waitRes != WAIT_OBJECT_0 + 1)
                    {
                        CancelIoEx(pipe, &ov);
                        GetOverlappedResult(pipe, &ov, &bytesRead, TRUE);
                        break;
                    }
                    if (!GetOverlappedResult(pipe, &ov, &bytesRead, FALSE))
                    {
                        break;
                    }
                }
                else
                {
                    break;
                }
            }

            if (bytesRead == 0)
                break;

            constexpr size_t kMaxPipeScriptBytes = 16ULL * 1024ULL * 1024ULL;
            if (script.size() + bytesRead > kMaxPipeScriptBytes)
            {
                GLLog::Write("[Bridge] Pipe script exceeded 16 MB cap; dropping.");
                script.clear();
                break;
            }
            script.append(buffer, bytesRead);
        }

        CloseHandle(readEvent);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);

        if (!script.empty())
        {
            GLLog::Write("[Bridge] Pipe received %zu bytes.", script.size());
            Execution::QueueScript(script);
        }
    }

    static void RunPipeServer()
    {
        PSECURITY_DESCRIPTOR pSD = nullptr;
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;

        // SYSTEM + current user only. No fallback: if the DACL can't be built,
        // don't open the pipe rather than opening it to everyone.
        if (!BridgeAuth::BuildCurrentUserPipeSd(&pSD))
        {
            GLLog::Write("[Bridge] Failed to build pipe security descriptor: %lu", GetLastError());
            return;
        }
        sa.lpSecurityDescriptor = pSD;
        const bool usedSddl = true;

        HANDLE connectEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (!connectEvent)
        {
            if (usedSddl && pSD)
                LocalFree(pSD);
            return;
        }

        while (g_Running.load())
        {
            HANDLE pipe = CreateNamedPipeA(
                "\\\\.\\pipe\\GLInternalPipe",
                PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES,
                0,
                65536,
                0,
                &sa
            );

            if (pipe == INVALID_HANDLE_VALUE)
            {
                if (WaitForSingleObject(g_StopEvent, 250) == WAIT_OBJECT_0)
                    break;
                continue;
            }

            ResetEvent(connectEvent);
            OVERLAPPED ov{};
            ov.hEvent = connectEvent;

            BOOL connected = ConnectNamedPipe(pipe, &ov);
            if (!connected)
            {
                DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED)
                {
                    connected = TRUE;
                }
                else if (err == ERROR_IO_PENDING)
                {
                    HANDLE waitHandles[2] = { g_StopEvent, connectEvent };
                    DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                    if (waitRes == WAIT_OBJECT_0 + 1)
                    {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE);
                    }
                    else
                    {
                        CancelIoEx(pipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                        CloseHandle(pipe);
                        break;
                    }
                }
            }

            if (connected && g_Running.load())
            {
                std::thread(HandlePipeClient, pipe).detach();
            }
            else
            {
                CloseHandle(pipe);
            }
        }

        CloseHandle(connectEvent);
        if (usedSddl && pSD)
        {
            LocalFree(pSD);
        }
    }

    void Start()
    {
        if (g_Running.exchange(true))
            return;

        if (!g_StopEvent)
            g_StopEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        else
            ResetEvent(g_StopEvent);

        g_HttpThread = std::thread(RunHttpServer);
        g_PipeThread = std::thread(RunPipeServer);
    }

    void Stop()
    {
        g_Running.store(false);
        if (g_StopEvent)
        {
            SetEvent(g_StopEvent);
        }
        {
            std::lock_guard<std::mutex> lock(g_ServerMutex);
            if (g_Server)
            {
                g_Server->stop();
            }
        }

        if (g_HttpThread.joinable())
            g_HttpThread.join();
        if (g_PipeThread.joinable())
            g_PipeThread.join();

        while (g_ActivePipeClients.load() > 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        if (g_StopEvent)
        {
            CloseHandle(g_StopEvent);
            g_StopEvent = nullptr;
        }
    }
}
