#pragma once
// HyperionRelay — GLInternal side of the Hyperion emulator IPC.
// Reads HKCU\SOFTWARE\GL\HyperionEmulator, connects to the host,
// and provides a simple ping + relay interface.
//
// Usage in dllmain.cpp StepCallback (or wherever convenient):
//   HyperionRelay::EnsureConnected();
//   if (HyperionRelay::IsAlive()) { /* use relay */ }
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <filesystem>
#include <string>
#include <vector>
#include <atomic>
#include <cstdint>

namespace HyperionRelay {

static constexpr uint32_t kMagic       = 0x48594550u;
static constexpr uint8_t  kTypeStatus  = 0x01;
static constexpr uint8_t  kTypeRelay   = 0x02;
static constexpr uint8_t  kTypeQuery   = 0x03;
static const wchar_t*     kRegKey      = L"SOFTWARE\\GL\\HyperionEmulator";

static HANDLE   g_pipe  = INVALID_HANDLE_VALUE;
static std::vector<uint8_t> g_token;
static std::atomic<bool>    g_alive{ false };

static bool WriteExact(HANDLE pipe, const void* src, DWORD len) noexcept {
    DWORD written = 0, total = 0;
    while (total < len) {
        if (!WriteFile(pipe, static_cast<const char*>(src) + total,
                       len - total, &written, nullptr) || written == 0)
            return false;
        total += written;
    }
    return true;
}

static bool ReadExact(HANDLE pipe, void* dst, DWORD len) noexcept {
    DWORD read = 0, total = 0;
    while (total < len) {
        if (!ReadFile(pipe, static_cast<char*>(dst) + total,
                      len - total, &read, nullptr) || read == 0)
            return false;
        total += read;
    }
    return true;
}

static bool WriteFrame(uint8_t type, const void* data, DWORD len) noexcept {
    if (g_pipe == INVALID_HANDLE_VALUE) return false;
    if (!WriteExact(g_pipe, &kMagic, 4)) return false;
    if (!WriteExact(g_pipe, &type,   1)) return false;
    if (!WriteExact(g_pipe, &len,    4)) return false;
    if (len && data && !WriteExact(g_pipe, data, len)) return false;
    return true;
}

struct Frame {
    uint32_t             magic;
    uint8_t              type;
    std::vector<uint8_t> payload;
};

static bool ReadFrame(Frame& out) noexcept {
    if (g_pipe == INVALID_HANDLE_VALUE) return false;
    if (!ReadExact(g_pipe, &out.magic, 4)) return false;
    if (out.magic != kMagic)               return false;
    if (!ReadExact(g_pipe, &out.type,  1)) return false;
    DWORD payLen = 0;
    if (!ReadExact(g_pipe, &payLen,    4)) return false;
    if (payLen) {
        out.payload.resize(payLen);
        if (!ReadExact(g_pipe, out.payload.data(), payLen)) return false;
    }
    return true;
}

static bool ReadRegistryPipeName(std::wstring& pipeName, DWORD& hostPid) noexcept {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_QUERY_VALUE, &hk) != ERROR_SUCCESS)
        return false;

    wchar_t nameBuf[256] = {};
    DWORD nameSz = sizeof(nameBuf), type = 0;
    bool ok = RegQueryValueExW(hk, L"PipeName", nullptr, &type,
                reinterpret_cast<BYTE*>(nameBuf), &nameSz) == ERROR_SUCCESS
              && type == REG_SZ;
    if (ok) pipeName = nameBuf;

    DWORD pidSz = sizeof(hostPid);
    RegQueryValueExW(hk, L"HostPid", nullptr, &type,
                     reinterpret_cast<BYTE*>(&hostPid), &pidSz);

    BYTE tokBuf[32] = {};
    DWORD tokSz = sizeof(tokBuf);
    if (RegQueryValueExW(hk, L"Token", nullptr, &type, tokBuf, &tokSz) == ERROR_SUCCESS
        && type == REG_BINARY)
        g_token.assign(tokBuf, tokBuf + tokSz);

    RegCloseKey(hk);
    return ok && !g_token.empty();
}

// Try to spawn GLHyperionEmulator.exe from the same directory as GLInternal.dll.
static bool LaunchHost(bool silent) noexcept {
    wchar_t selfPath[MAX_PATH]{};
    if (!GetModuleFileNameW(GetModuleHandleW(L"GLInternal.dll"), selfPath, MAX_PATH))
        return false;

    std::filesystem::path dir = std::filesystem::path(selfPath).parent_path();
    std::filesystem::path exe = dir / L"GLHyperionEmulator.exe";
    if (!std::filesystem::exists(exe)) return false;

    std::wstring cmdLine = L"\"" + exe.wstring() + L"\"";
    if (silent) cmdLine += L" --silent";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr,
                        FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// ---- Public API ----

// Connect to the host, launching it first if needed.
// Call once from StepCallback after game is initialized.
inline bool EnsureConnected() noexcept {
    if (g_pipe != INVALID_HANDLE_VALUE) return true;

    std::wstring pipeName;
    DWORD hostPid = 0;

    if (!ReadRegistryPipeName(pipeName, hostPid)) {
        // No registry entry — try launching the host.
        LaunchHost(/*silent=*/true);
        Sleep(2000);
        if (!ReadRegistryPipeName(pipeName, hostPid)) return false;
    }

    // Verify host process is alive.
    HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, hostPid);
    if (hp) {
        bool alive = WaitForSingleObject(hp, 0) == WAIT_TIMEOUT;
        CloseHandle(hp);
        if (!alive) return false;
    }

    for (int i = 0; i < 5; ++i) {
        g_pipe = CreateFileW(pipeName.c_str(),
                             GENERIC_READ | GENERIC_WRITE,
                             0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (g_pipe != INVALID_HANDLE_VALUE) break;
        if (GetLastError() == ERROR_PIPE_BUSY)
            WaitNamedPipeW(pipeName.c_str(), 1000);
        else
            Sleep(200);
    }
    if (g_pipe == INVALID_HANDLE_VALUE) return false;

    // Auth: send token as first query frame.
    if (!g_token.empty()) {
        if (!WriteFrame(kTypeQuery, g_token.data(), static_cast<DWORD>(g_token.size()))) {
            CloseHandle(g_pipe);
            g_pipe = INVALID_HANDLE_VALUE;
            return false;
        }
        Frame resp{};
        if (!ReadFrame(resp) || resp.type != kTypeStatus ||
            resp.payload.empty() || resp.payload[0] != 0x01) {
            CloseHandle(g_pipe);
            g_pipe = INVALID_HANDLE_VALUE;
            return false;
        }
    }

    g_alive.store(true);
    return true;
}

inline bool IsAlive() noexcept {
    return g_alive.load() && g_pipe != INVALID_HANDLE_VALUE;
}

// Ping the host: returns true if host is clean and responsive.
inline bool Ping() noexcept {
    if (!IsAlive()) return false;
    static const uint8_t kPing[1] = { 0xFF };
    if (!WriteFrame(kTypeQuery, kPing, 1)) {
        g_alive.store(false);
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
        return false;
    }
    Frame resp{};
    if (!ReadFrame(resp)) {
        g_alive.store(false);
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
        return false;
    }
    return resp.type == kTypeStatus && !resp.payload.empty() && resp.payload[0] == 0x01;
}

// Send a Hyperion challenge/query to the host and receive its response.
inline bool RelayQuery(const std::vector<uint8_t>& query,
                        std::vector<uint8_t>&       outResponse) noexcept
{
    if (!IsAlive()) return false;
    if (!WriteFrame(kTypeQuery, query.data(), static_cast<DWORD>(query.size()))) {
        g_alive.store(false);
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
        return false;
    }
    Frame resp{};
    if (!ReadFrame(resp) || resp.type != kTypeRelay) {
        g_alive.store(false);
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
        return false;
    }
    outResponse = std::move(resp.payload);
    return true;
}

inline void Disconnect() noexcept {
    g_alive.store(false);
    if (g_pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
    }
}

} // namespace HyperionRelay
