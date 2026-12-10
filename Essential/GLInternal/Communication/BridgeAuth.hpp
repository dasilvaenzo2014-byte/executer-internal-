#pragma once
// Shared auth helpers for the local script bridges (HTTP + named pipe).
// Kept in sync with GLExternal-main/GLExternal/Roblox/Communication/BridgeAuth.hpp.
//
// HTTP: every request must carry "X-GL-Token: <token>". The token is random per
// run and written to %LOCALAPPDATA%\GLExecutor\bridge.token, which only the
// current user can read. A custom header also forces a CORS preflight that we
// never answer, so browser pages can't reach the bridge at all. Requests with an
// Origin header or a non-loopback Host (DNS rebinding) are rejected outright.
//
// Pipe: DACL grants access to SYSTEM and the current user only.

#include <Windows.h>
#include <bcrypt.h>
#include <sddl.h>
#include <filesystem>
#include <fstream>
#include <string>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")

namespace BridgeAuth
{
    inline const std::string& Token()
    {
        static const std::string token = [] {
            unsigned char raw[32]{};
            BCryptGenRandom(nullptr, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            static const char* hex = "0123456789abcdef";
            std::string s;
            for (unsigned char b : raw) { s += hex[b >> 4]; s += hex[b & 0xF]; }
            return s;
        }();
        return token;
    }

    inline std::filesystem::path TokenPath()
    {
        char buf[MAX_PATH]{};
        DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", buf, MAX_PATH);
        std::filesystem::path base = (n && n < MAX_PATH) ? std::filesystem::path(buf) : std::filesystem::temp_directory_path();
        return base / "GLExecutor" / "bridge.token";
    }

    // Writes the token file. %LOCALAPPDATA% inherits a user-only DACL.
    inline bool PublishToken()
    {
        std::error_code ec;
        auto p = TokenPath();
        std::filesystem::create_directories(p.parent_path(), ec);
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << Token();
        return static_cast<bool>(f);
    }

    inline void RevokeToken()
    {
        std::error_code ec;
        std::filesystem::remove(TokenPath(), ec);
    }

    inline bool ConstantTimeEquals(const std::string& a, const std::string& b)
    {
        if (a.size() != b.size()) return false;
        unsigned char diff = 0;
        for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
        return diff == 0;
    }

    inline bool IsLoopbackHost(std::string host)
    {
        auto colon = host.rfind(':');
        if (colon != std::string::npos && host.find(']') == std::string::npos) host.resize(colon);
        return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
    }

    // Returns 0 if allowed, otherwise the HTTP status to reply with.
    template <typename Request>
    inline int CheckHttpRequest(const Request& req)
    {
        if (req.has_header("Origin")) return 403;
        if (!IsLoopbackHost(req.get_header_value("Host"))) return 403;
        if (!ConstantTimeEquals(req.get_header_value("X-GL-Token"), Token())) return 401;
        return 0;
    }

    // Security descriptor: SYSTEM + current user, protected (no inheritance).
    // Caller frees *outSd with LocalFree.
    inline bool BuildCurrentUserPipeSd(PSECURITY_DESCRIPTOR* outSd)
    {
        *outSd = nullptr;
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;

        DWORD len = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
        std::string buf(len, '\0');
        bool ok = len && GetTokenInformation(tok, TokenUser, buf.data(), len, &len);
        CloseHandle(tok);
        if (!ok) return false;

        LPSTR sidStr = nullptr;
        if (!ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &sidStr)) return false;
        std::string sddl = std::string("D:P(A;;GA;;;SY)(A;;GA;;;") + sidStr + ")";
        LocalFree(sidStr);

        return ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl.c_str(), SDDL_REVISION_1, outSd, nullptr) == TRUE;
    }
}
