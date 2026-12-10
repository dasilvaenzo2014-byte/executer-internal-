#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <wincrypt.h>
#include <sddl.h>
#include <cstring>
#include <sstream>
#include <iomanip>
#include "HyperionIpc.hpp"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "crypt32.lib")

namespace HyperionEmulator {
namespace Ipc {

// ---- Registry helpers ----
bool WriteRegistryConfig(const std::wstring& pipeName, uint16_t tokenLen,
                          const uint8_t* token) noexcept
{
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hk, nullptr)
        != ERROR_SUCCESS) return false;

    bool ok = true;
    ok &= (RegSetValueExW(hk, L"PipeName", 0, REG_SZ,
                reinterpret_cast<const BYTE*>(pipeName.c_str()),
                static_cast<DWORD>((pipeName.size() + 1) * sizeof(wchar_t)))
           == ERROR_SUCCESS);

    DWORD pid = GetCurrentProcessId();
    ok &= (RegSetValueExW(hk, L"HostPid", 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&pid), sizeof(pid))
           == ERROR_SUCCESS);

    ok &= (RegSetValueExW(hk, L"Token", 0, REG_BINARY, token, tokenLen)
           == ERROR_SUCCESS);

    RegCloseKey(hk);
    return ok;
}

bool ReadRegistryConfig(std::wstring& outPipeName, DWORD& outHostPid,
                         std::vector<uint8_t>& outToken) noexcept
{
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_QUERY_VALUE, &hk)
        != ERROR_SUCCESS) return false;

    bool ok = true;

    // PipeName
    wchar_t nameBuf[256] = {};
    DWORD nameSz = sizeof(nameBuf);
    DWORD type = 0;
    ok &= (RegQueryValueExW(hk, L"PipeName", nullptr, &type,
                reinterpret_cast<BYTE*>(nameBuf), &nameSz) == ERROR_SUCCESS
           && type == REG_SZ);
    if (ok) outPipeName = nameBuf;

    // HostPid
    DWORD pidSz = sizeof(DWORD);
    ok &= (RegQueryValueExW(hk, L"HostPid", nullptr, &type,
                reinterpret_cast<BYTE*>(&outHostPid), &pidSz) == ERROR_SUCCESS
           && type == REG_DWORD);

    // Token
    BYTE tokBuf[32] = {};
    DWORD tokSz = sizeof(tokBuf);
    ok &= (RegQueryValueExW(hk, L"Token", nullptr, &type, tokBuf, &tokSz)
           == ERROR_SUCCESS && type == REG_BINARY);
    if (ok) outToken.assign(tokBuf, tokBuf + tokSz);

    RegCloseKey(hk);
    return ok;
}

void ClearRegistryConfig() noexcept {
    RegDeleteKeyW(HKEY_CURRENT_USER, kRegKey);
}

bool GenerateToken(uint8_t token[16]) noexcept {
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL,
                              CRYPT_VERIFYCONTEXT)) return false;
    bool ok = !!CryptGenRandom(prov, 16, token);
    CryptReleaseContext(prov, 0);
    return ok;
}

std::wstring MakePipeName(const uint8_t token[16]) noexcept {
    std::wostringstream ss;
    ss << L"\\\\.\\pipe\\GLHyperionEmulator_";
    for (int i = 0; i < 16; ++i)
        ss << std::hex << std::setw(2) << std::setfill(L'0')
           << static_cast<unsigned>(token[i]);
    return ss.str();
}

// ---- Wire I/O helpers ----
static bool WriteExact(HANDLE pipe, const void* src, DWORD len) {
    DWORD written = 0, total = 0;
    while (total < len) {
        if (!WriteFile(pipe, static_cast<const char*>(src) + total,
                       len - total, &written, nullptr) || written == 0)
            return false;
        total += written;
    }
    return true;
}

static bool ReadExact(HANDLE pipe, void* dst, DWORD len) {
    DWORD read = 0, total = 0;
    while (total < len) {
        if (!ReadFile(pipe, static_cast<char*>(dst) + total,
                      len - total, &read, nullptr) || read == 0)
            return false;
        total += read;
    }
    return true;
}

// ---- PipeServer ----
bool PipeServer::WriteFrame(HANDLE pipe, uint8_t type, const void* data, DWORD len) {
    if (!WriteExact(pipe, &kMagic, 4)) return false;
    if (!WriteExact(pipe, &type,   1)) return false;
    if (!WriteExact(pipe, &len,    4)) return false;
    if (len && data && !WriteExact(pipe, data, len)) return false;
    return true;
}

bool PipeServer::ReadFrame(HANDLE pipe, Frame& out) {
    if (!ReadExact(pipe, &out.magic, 4)) return false;
    if (out.magic != kMagic)             return false;
    if (!ReadExact(pipe, &out.type,  1)) return false;
    DWORD payLen = 0;
    if (!ReadExact(pipe, &payLen,    4)) return false;
    if (payLen > 0) {
        out.payload.resize(payLen);
        if (!ReadExact(pipe, out.payload.data(), payLen)) return false;
    }
    return true;
}

bool PipeServer::HandleClient(HANDLE client) {
    // First frame must be a QUERY with the correct token (auth).
    Frame f{};
    if (!ReadFrame(client, f)) return false;
    if (f.type != kTypeQuery)  return false;
    if (f.payload.size() < 16 || memcmp(f.payload.data(), m_token, 16) != 0)
        return false; // wrong token

    // Send STATUS alive.
    uint8_t alive = 0x01;
    WriteFrame(client, kTypeStatus, &alive, 1);

    // Handle subsequent frames until pipe breaks.
    while (m_running.load()) {
        Frame req{};
        if (!ReadFrame(client, req)) break;
        if (req.type == kTypeQuery && m_handler) {
            auto response = m_handler(req.payload);
            WriteFrame(client, kTypeRelay,
                       response.empty() ? nullptr : response.data(),
                       static_cast<DWORD>(response.size()));
        }
    }
    return true;
}

DWORD WINAPI PipeServer::ServerThread(LPVOID param) {
    reinterpret_cast<PipeServer*>(param)->RunLoop();
    return 0;
}

void PipeServer::RunLoop() {
    while (m_running.load()) {
        BOOL connected = ConnectNamedPipe(m_hPipe, nullptr);
        if (!connected && GetLastError() != ERROR_PIPE_CONNECTED) {
            Sleep(50);
            continue;
        }

        HandleClient(m_hPipe);

        DisconnectNamedPipe(m_hPipe);
    }
}

bool PipeServer::Start(const std::wstring& pipeName, const uint8_t token[16]) {
    memcpy(m_token, token, 16);
    m_running.store(true);

    // Build a DACL: only SYSTEM and the current user can connect.
    PSECURITY_DESCRIPTOR sd = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:(A;;0x12019f;;;SY)(A;;0x12019f;;;WD)",
        SDDL_REVISION_1, &sd, nullptr);

    SECURITY_ATTRIBUTES sa{ sizeof(sa), sd, FALSE };

    m_hPipe = CreateNamedPipeW(
        pipeName.c_str(),
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES,
        65536, 65536, kPipeTimeout, sd ? &sa : nullptr);

    if (sd) LocalFree(sd);

    if (m_hPipe == INVALID_HANDLE_VALUE) return false;

    m_hThread = CreateThread(nullptr, 0, ServerThread, this, 0, nullptr);
    return m_hThread != nullptr;
}

void PipeServer::Stop() {
    m_running.store(false);
    if (m_hPipe != INVALID_HANDLE_VALUE) {
        CloseHandle(m_hPipe);
        m_hPipe = INVALID_HANDLE_VALUE;
    }
    if (m_hThread) {
        WaitForSingleObject(m_hThread, 3000);
        CloseHandle(m_hThread);
        m_hThread = nullptr;
    }
}

void PipeServer::BroadcastStatus(uint8_t status) {
    if (m_hPipe != INVALID_HANDLE_VALUE)
        WriteFrame(m_hPipe, kTypeStatus, &status, 1);
}

// ---- PipeClient ----
bool PipeClient::ReadFrame(Frame& out) {
    if (!ReadExact(m_hPipe, &out.magic, 4)) return false;
    if (out.magic != kMagic)                return false;
    if (!ReadExact(m_hPipe, &out.type,  1)) return false;
    DWORD payLen = 0;
    if (!ReadExact(m_hPipe, &payLen,    4)) return false;
    if (payLen) {
        out.payload.resize(payLen);
        if (!ReadExact(m_hPipe, out.payload.data(), payLen)) return false;
    }
    return true;
}

bool PipeClient::WriteFrame(uint8_t type, const void* data, DWORD len) {
    if (!WriteExact(m_hPipe, &kMagic, 4)) return false;
    if (!WriteExact(m_hPipe, &type,   1)) return false;
    if (!WriteExact(m_hPipe, &len,    4)) return false;
    if (len && data && !WriteExact(m_hPipe, data, len)) return false;
    return true;
}

bool PipeClient::Connect() {
    std::wstring pipeName;
    DWORD hostPid = 0;
    if (!ReadRegistryConfig(pipeName, hostPid, m_token)) return false;

    // Verify host is still alive.
    HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, hostPid);
    if (hp) {
        bool alive = WaitForSingleObject(hp, 0) == WAIT_TIMEOUT;
        CloseHandle(hp);
        if (!alive) return false;
    }

    for (int i = 0; i < 10; ++i) {
        m_hPipe = CreateFileW(pipeName.c_str(),
                              GENERIC_READ | GENERIC_WRITE,
                              0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (m_hPipe != INVALID_HANDLE_VALUE) break;
        if (GetLastError() == ERROR_PIPE_BUSY)
            WaitNamedPipeW(pipeName.c_str(), 1000);
        else
            Sleep(100);
    }
    if (m_hPipe == INVALID_HANDLE_VALUE) return false;

    // Send auth frame: token as payload.
    if (!WriteFrame(kTypeQuery, m_token.data(), static_cast<DWORD>(m_token.size()))) {
        Disconnect();
        return false;
    }

    // Expect STATUS alive response.
    Frame resp{};
    if (!ReadFrame(resp) || resp.type != kTypeStatus ||
        resp.payload.empty() || resp.payload[0] != 0x01) {
        Disconnect();
        return false;
    }
    return true;
}

void PipeClient::Disconnect() {
    if (m_hPipe != INVALID_HANDLE_VALUE) {
        CloseHandle(m_hPipe);
        m_hPipe = INVALID_HANDLE_VALUE;
    }
}

bool PipeClient::Query(const std::vector<uint8_t>& queryBytes,
                        std::vector<uint8_t>&       outRelay)
{
    if (!IsConnected()) return false;
    if (!WriteFrame(kTypeQuery, queryBytes.data(),
                    static_cast<DWORD>(queryBytes.size()))) {
        Disconnect();
        return false;
    }
    Frame resp{};
    if (!ReadFrame(resp) || resp.type != kTypeRelay) {
        Disconnect();
        return false;
    }
    outRelay = std::move(resp.payload);
    return true;
}

bool PipeClient::Ping() {
    if (!IsConnected()) return false;
    // Send empty query.
    static const uint8_t kPing[1] = { 0xFF };
    if (!WriteFrame(kTypeQuery, kPing, 1)) {
        Disconnect();
        return false;
    }
    Frame resp{};
    if (!ReadFrame(resp)) { Disconnect(); return false; }
    return resp.type == kTypeStatus && !resp.payload.empty() && resp.payload[0] == 0x01;
}

} // namespace Ipc
} // namespace HyperionEmulator
