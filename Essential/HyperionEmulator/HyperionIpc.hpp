#pragma once
// Named pipe IPC + Registry config for the Hyperion emulator host.
//
// Registry key: HKCU\SOFTWARE\GL\HyperionEmulator
//   PipeName  REG_SZ     \\.\pipe\GLHyperionEmulator_<token>
//   HostPid   REG_DWORD  <host process PID>
//   Token     REG_BINARY 16 random bytes (auth guard)
//
// Protocol (pipe, little-endian):
//   Host -> Client: [4-byte magic 0x48594550 "HYEP"][1-byte type][payload...]
//   Type 0x01 = STATUS  (1-byte: 0x01=alive, 0x00=shutting down)
//   Type 0x02 = RELAY   (N-byte opaque Hyperion response blob)
//   Client -> Host: same framing, type 0x03 = QUERY (N-byte challenge/query bytes)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include <atomic>

namespace HyperionEmulator {
namespace Ipc {

static constexpr uint32_t kMagic       = 0x48594550u; // "HYEP"
static constexpr uint8_t  kTypeStatus  = 0x01;
static constexpr uint8_t  kTypeRelay   = 0x02;
static constexpr uint8_t  kTypeQuery   = 0x03;
static constexpr DWORD    kPipeTimeout = 5000; // ms

static const wchar_t* kRegKey = L"SOFTWARE\\GL\\HyperionEmulator";

// ---- Registry helpers ----
bool WriteRegistryConfig(const std::wstring& pipeName, uint16_t tokenLen,
                          const uint8_t* token) noexcept;

bool ReadRegistryConfig(std::wstring& outPipeName, DWORD& outHostPid,
                         std::vector<uint8_t>& outToken) noexcept;

void ClearRegistryConfig() noexcept;

// Generate a 16-byte random token (CryptGenRandom).
bool GenerateToken(uint8_t token[16]) noexcept;

// Build the pipe name from the token.
std::wstring MakePipeName(const uint8_t token[16]) noexcept;

// ---- Wire frame ----
struct Frame {
    uint32_t             magic;
    uint8_t              type;
    std::vector<uint8_t> payload;
};

// ---- Server (host side) ----
class PipeServer {
public:
    // Called when a QUERY frame arrives; return a RELAY payload to send back.
    using QueryHandler = std::function<std::vector<uint8_t>(const std::vector<uint8_t>&)>;

    PipeServer() = default;
    ~PipeServer() { Stop(); }

    // Create the pipe and start listening. Auth: only connections with the
    // right token (checked in the first frame) are accepted.
    bool Start(const std::wstring& pipeName, const uint8_t token[16]);
    void Stop();

    void SetQueryHandler(QueryHandler h) { m_handler = std::move(h); }

    // Broadcast a STATUS frame to all connected clients.
    void BroadcastStatus(uint8_t status);

private:
    HANDLE           m_hPipe     = INVALID_HANDLE_VALUE;
    HANDLE           m_hStop     = nullptr;
    HANDLE           m_hThread   = nullptr;
    uint8_t          m_token[16] = {};
    QueryHandler     m_handler;
    std::atomic<bool> m_running { false };

    static DWORD WINAPI ServerThread(LPVOID param);
    void RunLoop();
    bool HandleClient(HANDLE client);
    bool ReadFrame(HANDLE pipe, Frame& out);
    bool WriteFrame(HANDLE pipe, uint8_t type, const void* data, DWORD len);
};

// ---- Client (GLInternal side) ----
class PipeClient {
public:
    ~PipeClient() { Disconnect(); }

    // Connect using config from registry. Verifies token.
    bool Connect();
    void Disconnect();
    bool IsConnected() const noexcept { return m_hPipe != INVALID_HANDLE_VALUE; }

    // Send a QUERY and receive the RELAY response.
    bool Query(const std::vector<uint8_t>& queryBytes,
               std::vector<uint8_t>&       outRelay);

    // Check if host is alive (STATUS ping).
    bool Ping();

private:
    HANDLE           m_hPipe = INVALID_HANDLE_VALUE;
    std::vector<uint8_t> m_token;

    bool ReadFrame(Frame& out);
    bool WriteFrame(uint8_t type, const void* data, DWORD len);
};

} // namespace Ipc
} // namespace HyperionEmulator
