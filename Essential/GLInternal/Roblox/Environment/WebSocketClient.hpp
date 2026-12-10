#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// WinHttpWebSocket* (WinHttpWebSocketCompleteUpgrade/Send/Receive/Close) are declared in
// winhttp.h only for _WIN32_WINNT >= _WIN32_WINNT_WINBLUE (Windows 8.1) -- force it even
// though the project targets Windows 10, since nothing else in this project pins WINVER.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0603
#elif _WIN32_WINNT < 0x0603
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0603
#endif
#include <Windows.h>
#include <winhttp.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "HttpCrypt.hpp"
#include "../../Logger.hpp"

#pragma comment(lib, "winhttp.lib")

// Lua-visible WebSocket client: WebSocket.connect(url) -> {Send, Close, OnMessage, OnClose}.
// Networking lives entirely here, independent of the Lua binding (Environment.cpp owns that).
// Uses WinHTTP's native WebSocket upgrade (already linked for http.request/HttpGet), so there
// is no hand-rolled frame parsing, masking or TLS here -- Windows does it.
namespace WebSocketClient
{
    enum class EventType { Message, Close, Error };

    struct WsEvent
    {
        EventType type;
        std::string data; // message payload, or the close/error reason
    };

    namespace detail
    {
        // One queued event per connection costs at most a small string; capped so a script
        // that never drains (missing OnMessage, or a stalled Step hook) can't grow this
        // unbounded -- same "bounded, not unbounded" rule as the GC heap walk elsewhere.
        constexpr size_t kMaxQueuedEvents = 4096;

        struct Connection
        {
            HINTERNET hSession = nullptr;
            HINTERNET hConnect = nullptr;
            HINTERNET hWebSocket = nullptr;
            std::thread reader;
            std::atomic<bool> closing{ false };
            std::atomic<bool> readerDone{ false };

            std::mutex eventMutex;
            std::deque<WsEvent> events;

            ~Connection()
            {
                closing.store(true);
                if (hWebSocket)
                    WinHttpWebSocketClose(hWebSocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
                if (reader.joinable())
                    reader.join();
                if (hWebSocket) WinHttpCloseHandle(hWebSocket);
                if (hConnect) WinHttpCloseHandle(hConnect);
                if (hSession) WinHttpCloseHandle(hSession);
            }
        };

        inline std::mutex& RegistryMutex()
        {
            static std::mutex m;
            return m;
        }

        inline std::map<uint64_t, std::shared_ptr<Connection>>& Registry()
        {
            static std::map<uint64_t, std::shared_ptr<Connection>> reg;
            return reg;
        }

        inline std::atomic<uint64_t>& NextId()
        {
            static std::atomic<uint64_t> id{ 1 };
            return id;
        }

        // Minimal manual URL split -- WinHttpCrackUrl only recognizes http/https/ftp
        // schemes well; ws/wss need the secure flag derived ourselves anyway, so this
        // avoids relying on undocumented scheme-fallback behavior for an unknown scheme.
        struct ParsedUrl
        {
            bool secure = false;
            std::wstring host;
            INTERNET_PORT port = 0;
            std::wstring pathAndQuery = L"/";
            bool ok = false;
        };

        inline ParsedUrl ParseWsUrl(const std::string& url)
        {
            ParsedUrl out;
            std::string rest = url;
            std::string scheme;
            auto schemeEnd = rest.find("://");
            if (schemeEnd == std::string::npos)
                return out;
            scheme = rest.substr(0, schemeEnd);
            for (auto& c : scheme) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            if (scheme != "ws" && scheme != "wss")
                return out;
            out.secure = (scheme == "wss");
            rest = rest.substr(schemeEnd + 3);

            std::string authority = rest;
            std::string pathPart = "/";
            auto slashPos = rest.find('/');
            if (slashPos != std::string::npos)
            {
                authority = rest.substr(0, slashPos);
                pathPart = rest.substr(slashPos);
            }
            if (authority.empty())
                return out;

            std::string hostPart = authority;
            INTERNET_PORT port = out.secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
            auto colonPos = authority.find(':');
            if (colonPos != std::string::npos)
            {
                hostPart = authority.substr(0, colonPos);
                std::string portStr = authority.substr(colonPos + 1);
                if (!portStr.empty())
                {
                    int p = atoi(portStr.c_str());
                    if (p > 0 && p < 65536)
                        port = static_cast<INTERNET_PORT>(p);
                }
            }
            if (hostPart.empty())
                return out;

            out.host = HttpCrypt::Utf8ToWide(hostPart);
            if (HttpCrypt::IsBlockedHost(out.host))
                return out;
            out.port = port;
            out.pathAndQuery = HttpCrypt::Utf8ToWide(pathPart);
            out.ok = true;
            return out;
        }

        inline void PushEvent(const std::shared_ptr<Connection>& conn, EventType type, std::string data)
        {
            std::lock_guard<std::mutex> lock(conn->eventMutex);
            if (conn->events.size() >= kMaxQueuedEvents)
                conn->events.pop_front(); // drop oldest rather than grow unbounded
            conn->events.push_back(WsEvent{ type, std::move(data) });
        }

        inline void ReaderThread(std::shared_ptr<Connection> conn)
        {
            std::vector<char> buf(8192);
            std::string assembled;
            while (!conn->closing.load())
            {
                DWORD bytesRead = 0;
                WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType{};
                DWORD res = WinHttpWebSocketReceive(conn->hWebSocket, buf.data(), static_cast<DWORD>(buf.size()),
                    &bytesRead, &bufferType);

                if (res != ERROR_SUCCESS)
                {
                    PushEvent(conn, EventType::Error, "WinHttpWebSocketReceive failed (" + std::to_string(res) + ")");
                    break;
                }

                if (bufferType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
                {
                    PushEvent(conn, EventType::Close, "remote closed");
                    break;
                }

                if (assembled.size() + bytesRead > 16ULL * 1024ULL * 1024ULL)
                {
                    PushEvent(conn, EventType::Error, "WebSocket message exceeded 16 MB cap");
                    break;
                }
                assembled.append(buf.data(), bytesRead);

                const bool isFinal = (bufferType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
                                      bufferType == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE);
                if (isFinal)
                {
                    PushEvent(conn, EventType::Message, std::move(assembled));
                    assembled.clear();
                }
                // *_FRAGMENT_BUFFER_TYPE values just keep accumulating into `assembled`.
            }
            conn->readerDone.store(true);
        }
    } // namespace detail

    namespace detail
    {
        inline std::string NarrowForDiag(const std::wstring& w)
        {
            if (w.empty())
                return {};
            int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0)
                return {};
            std::string out(static_cast<size_t>(len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
            return out;
        }
    }

    // Opens the connection synchronously (the HTTP upgrade handshake), then hands the
    // live socket to a background reader thread. Returns 0 on failure with *outError set.
    inline uint64_t Connect(const std::string& url, std::string* outError)
    {
        detail::ParsedUrl parsed = detail::ParseWsUrl(url);
        if (!parsed.ok)
        {
            if (outError) *outError = "invalid ws:// or wss:// url";
            return 0;
        }
        const std::string hostDiag = detail::NarrowForDiag(parsed.host) + ":" + std::to_string(parsed.port);

        auto conn = std::make_shared<detail::Connection>();
        // AUTOMATIC_PROXY (WPAD/PAC auto-detect) instead of DEFAULT_PROXY (static IE
        // settings only, often effectively "no proxy") -- on a network that requires
        // proxy auto-detection to reach anything outside it, DEFAULT_PROXY can fail
        // name resolution/connect entirely where AUTOMATIC_PROXY succeeds.
        conn->hSession = WinHttpOpen(L"Roblox/WinInet", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!conn->hSession)
        {
            if (outError) *outError = "WinHttpOpen failed (" + std::to_string(GetLastError()) + ")";
            return 0;
        }

        conn->hConnect = WinHttpConnect(conn->hSession, parsed.host.c_str(), parsed.port, 0);
        if (!conn->hConnect)
        {
            if (outError) *outError = "WinHttpConnect to " + hostDiag + " failed (" + std::to_string(GetLastError()) + ")";
            return 0;
        }

        DWORD flags = parsed.secure ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(conn->hConnect, L"GET", parsed.pathAndQuery.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest)
        {
            if (outError) *outError = "WinHttpOpenRequest failed (" + std::to_string(GetLastError()) + ")";
            return 0;
        }

        if (!WinHttpSetOption(hRequest, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0))
        {
            if (outError) *outError = "WinHttpSetOption(UPGRADE_TO_WEB_SOCKET) failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(hRequest);
            return 0;
        }

        if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(hRequest, nullptr))
        {
            if (outError) *outError = "WinHttpSendRequest/ReceiveResponse to " + hostDiag + " failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(hRequest);
            return 0;
        }

        HINTERNET hWebSocket = WinHttpWebSocketCompleteUpgrade(hRequest, 0);
        WinHttpCloseHandle(hRequest); // per WinHTTP docs: always close the request handle after the upgrade call
        if (!hWebSocket)
        {
            if (outError) *outError = "WinHttpWebSocketCompleteUpgrade failed (" + std::to_string(GetLastError()) + ")";
            return 0;
        }

        conn->hWebSocket = hWebSocket;

        uint64_t id = detail::NextId().fetch_add(1);
        {
            std::lock_guard<std::mutex> lock(detail::RegistryMutex());
            detail::Registry()[id] = conn;
        }

        conn->reader = std::thread(detail::ReaderThread, conn);
        GLLog::Write("[WebSocket] Connected id=%llu host upgrade ok.", static_cast<unsigned long long>(id));
        return id;
    }

    inline bool Send(uint64_t id, const std::string& data)
    {
        std::shared_ptr<detail::Connection> conn;
        {
            std::lock_guard<std::mutex> lock(detail::RegistryMutex());
            auto it = detail::Registry().find(id);
            if (it == detail::Registry().end())
                return false;
            conn = it->second;
        }
        if (!conn || !conn->hWebSocket || conn->closing.load())
            return false;

        DWORD res = WinHttpWebSocketSend(conn->hWebSocket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            const_cast<char*>(data.data()), static_cast<DWORD>(data.size()));
        return res == ERROR_SUCCESS;
    }

    inline void Close(uint64_t id)
    {
        std::shared_ptr<detail::Connection> conn;
        {
            std::lock_guard<std::mutex> lock(detail::RegistryMutex());
            auto it = detail::Registry().find(id);
            if (it == detail::Registry().end())
                return;
            conn = it->second;
            detail::Registry().erase(it);
        }
        // conn's destructor (now the only owner, assuming no event is mid-drain) closes
        // the socket and joins the reader thread.
    }

    // Called once per Step tick from the main Lua thread. Drains at most `maxPerConn`
    // events for every live connection into `outById`, bounding the work done per tick.
    inline void DrainAllEvents(std::map<uint64_t, std::vector<WsEvent>>& outById, size_t maxPerConn = 64)
    {
        std::vector<std::pair<uint64_t, std::shared_ptr<detail::Connection>>> snapshot;
        {
            std::lock_guard<std::mutex> lock(detail::RegistryMutex());
            for (auto& [id, conn] : detail::Registry())
                snapshot.emplace_back(id, conn);
        }

        for (auto& [id, conn] : snapshot)
        {
            std::lock_guard<std::mutex> lock(conn->eventMutex);
            if (conn->events.empty())
                continue;
            std::vector<WsEvent>& dst = outById[id];
            size_t n = (std::min)(maxPerConn, conn->events.size());
            for (size_t i = 0; i < n; ++i)
            {
                dst.push_back(std::move(conn->events.front()));
                conn->events.pop_front();
            }
        }
    }

    inline void CloseAll()
    {
        std::map<uint64_t, std::shared_ptr<detail::Connection>> copy;
        {
            std::lock_guard<std::mutex> lock(detail::RegistryMutex());
            copy = detail::Registry();
            detail::Registry().clear();
        }
        copy.clear(); // drops the shared_ptrs, running each Connection's destructor
    }
}
