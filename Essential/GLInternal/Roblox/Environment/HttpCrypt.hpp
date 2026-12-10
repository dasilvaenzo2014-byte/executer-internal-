#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include "Sha3.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cwctype>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace HttpCrypt
{
    struct HttpResponse
    {
        bool ok{ false };
        int statusCode{ 0 };
        std::string statusMessage;
        std::map<std::string, std::string> headers;
        std::string body;
        std::string error;
    };

    inline std::wstring Utf8ToWide(const std::string& s)
    {
        if (s.empty())
            return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (len <= 0)
            return {};
        std::wstring out(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
        return out;
    }

    inline std::string WideToUtf8(const std::wstring& s)
    {
        if (s.empty())
            return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
        if (len <= 0)
            return {};
        std::string out(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
        return out;
    }

    constexpr size_t kMaxHttpResponseBytes = 32ULL * 1024ULL * 1024ULL;

    inline bool IsBlockedHost(const std::wstring& host)
    {
        std::wstring lower;
        lower.reserve(host.size());
        for (wchar_t ch : host)
            lower.push_back(static_cast<wchar_t>(std::towlower(ch)));
        while (!lower.empty() && lower.back() == L'.')
            lower.pop_back();
        if (lower.empty())
            return true;
        if (lower == L"localhost" || lower == L"0.0.0.0" ||
            lower == L"::1" || lower == L"[::1]" || lower == L"0:0:0:0:0:0:0:1")
        {
            return true;
        }
        if (lower.rfind(L"127.", 0) == 0 || lower.rfind(L"169.254.", 0) == 0)
            return true;
        return false;
    }

    inline HttpResponse PerformHttpRequest(
        const std::string& method,
        const std::string& url,
        const std::map<std::string, std::string>& reqHeaders,
        const std::string& body)
    {
        HttpResponse resp;
        std::wstring wUrl = Utf8ToWide(url);
        if (wUrl.empty())
        {
            resp.error = "empty URL";
            return resp;
        }

        URL_COMPONENTS comps{};
        comps.dwStructSize = sizeof(comps);
        wchar_t hostBuf[512]{};
        wchar_t pathBuf[4096]{};
        comps.lpszHostName = hostBuf;
        comps.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
        comps.lpszUrlPath = pathBuf;
        comps.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));

        if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &comps))
        {
            resp.error = "WinHttpCrackUrl failed";
            return resp;
        }

        if (comps.nScheme != INTERNET_SCHEME_HTTP && comps.nScheme != INTERNET_SCHEME_HTTPS)
        {
            resp.error = "blocked non-http(s) URL scheme";
            return resp;
        }

        if (IsBlockedHost(hostBuf))
        {
            resp.error = "blocked loopback or link-local host";
            return resp;
        }

        HINTERNET hSession = WinHttpOpen(L"Roblox/WinInet", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession)
        {
            resp.error = "WinHttpOpen failed";
            return resp;
        }

        DWORD timeouts = 15000;
        WinHttpSetTimeouts(hSession, timeouts, timeouts, timeouts, timeouts);

        HINTERNET hConnect = WinHttpConnect(hSession, hostBuf, comps.nPort, 0);
        if (!hConnect)
        {
            WinHttpCloseHandle(hSession);
            resp.error = "WinHttpConnect failed";
            return resp;
        }

        std::wstring wMethod = Utf8ToWide(method.empty() ? "GET" : method);
        DWORD flags = (comps.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        const wchar_t* targetPath = pathBuf[0] ? pathBuf : L"/";

        HINTERNET hReq = WinHttpOpenRequest(hConnect, wMethod.c_str(), targetPath, nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hReq)
        {
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            resp.error = "WinHttpOpenRequest failed";
            return resp;
        }

        DWORD redirPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirPolicy, sizeof(redirPolicy));
        DWORD disableFlags = WINHTTP_DISABLE_COOKIES;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disableFlags, sizeof(disableFlags));

        std::wstring hdrBlock;
        for (const auto& kv : reqHeaders)
        {
            if (kv.first.find_first_of("\r\n:") != std::string::npos ||
                kv.second.find_first_of("\r\n") != std::string::npos)
            {
                continue;
            }
            hdrBlock += Utf8ToWide(kv.first);
            hdrBlock += L": ";
            hdrBlock += Utf8ToWide(kv.second);
            hdrBlock += L"\r\n";
        }
        if (!hdrBlock.empty())
        {
            WinHttpAddRequestHeaders(hReq, hdrBlock.c_str(), static_cast<DWORD>(hdrBlock.size()),
                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }

        LPVOID optBody = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
        DWORD bodyLen = static_cast<DWORD>(body.size());

        if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, optBody, bodyLen, bodyLen, 0) ||
            !WinHttpReceiveResponse(hReq, nullptr))
        {
            resp.error = "WinHttpSendRequest/ReceiveResponse failed (" + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(hReq);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return resp;
        }

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX))
        {
            resp.statusCode = static_cast<int>(statusCode);
        }

        wchar_t statusTextBuf[256]{};
        DWORD statusTextSize = sizeof(statusTextBuf);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_TEXT,
            WINHTTP_HEADER_NAME_BY_INDEX, statusTextBuf, &statusTextSize, WINHTTP_NO_HEADER_INDEX))
        {
            resp.statusMessage = WideToUtf8(std::wstring(statusTextBuf, statusTextSize / sizeof(wchar_t)));
            while (!resp.statusMessage.empty() && resp.statusMessage.back() == '\0')
                resp.statusMessage.pop_back();
        }

        DWORD rawHdrLen = 0;
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
            nullptr, &rawHdrLen, WINHTTP_NO_HEADER_INDEX);
        if (rawHdrLen > 0)
        {
            std::wstring rawHdrs(rawHdrLen / sizeof(wchar_t), L'\0');
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                rawHdrs.data(), &rawHdrLen, WINHTTP_NO_HEADER_INDEX))
            {
                std::string utf8Hdrs = WideToUtf8(rawHdrs);
                std::istringstream iss(utf8Hdrs);
                std::string line;
                bool firstLine = true;
                while (std::getline(iss, line))
                {
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    if (firstLine)
                    {
                        firstLine = false;
                        continue;
                    }
                    auto colon = line.find(':');
                    if (colon != std::string::npos)
                    {
                        std::string k = line.substr(0, colon);
                        std::string v = line.substr(colon + 1);
                        while (!v.empty() && v.front() == ' ')
                            v.erase(v.begin());
                        std::transform(k.begin(), k.end(), k.begin(),
                            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        resp.headers[k] = v;
                    }
                }
            }
        }

        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0)
        {
            size_t oldSz = resp.body.size();
            if (oldSz + avail > kMaxHttpResponseBytes)
            {
                resp.error = "HTTP response exceeded 32 MB cap";
                resp.body.clear();
                WinHttpCloseHandle(hReq);
                WinHttpCloseHandle(hConnect);
                WinHttpCloseHandle(hSession);
                return resp;
            }
            resp.body.resize(oldSz + avail);
            DWORD read = 0;
            if (!WinHttpReadData(hReq, resp.body.data() + oldSz, avail, &read))
                break;
            resp.body.resize(oldSz + read);
        }

        resp.ok = (resp.statusCode >= 200 && resp.statusCode < 400);
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return resp;
    }

    inline bool SetClipboardUtf8(const std::string& text)
    {
        std::wstring wide = Utf8ToWide(text);
        if (!OpenClipboard(nullptr))
            return false;
        EmptyClipboard();
        size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!hMem)
        {
            CloseClipboard();
            return false;
        }
        void* dst = GlobalLock(hMem);
        if (dst)
        {
            std::memcpy(dst, wide.c_str(), bytes);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        }
        else
        {
            GlobalFree(hMem);
            CloseClipboard();
            return false;
        }
        CloseClipboard();
        return true;
    }

    inline std::string Base64Encode(const std::string& in)
    {
        static constexpr char kAlphabet[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve(((in.size() + 2) / 3) * 4);
        int val = 0;
        int valb = -6;
        for (unsigned char c : in)
        {
            val = (val << 8) + c;
            valb += 8;
            while (valb >= 0)
            {
                out.push_back(kAlphabet[(val >> valb) & 0x3F]);
                valb -= 6;
            }
        }
        if (valb > -6)
            out.push_back(kAlphabet[((val << 8) >> (valb + 8)) & 0x3F]);
        while (out.size() % 4)
            out.push_back('=');
        return out;
    }

    inline std::string Base64Decode(const std::string& in)
    {
        static int s_table[256];
        static bool s_init = false;
        if (!s_init)
        {
            std::fill(std::begin(s_table), std::end(s_table), -1);
            static constexpr char kAlphabet[] =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            for (int i = 0; i < 64; ++i)
                s_table[static_cast<unsigned char>(kAlphabet[i])] = i;
            s_init = true;
        }
        std::string out;
        out.reserve((in.size() / 4) * 3);
        int val = 0;
        int valb = -8;
        for (unsigned char c : in)
        {
            int d = s_table[c];
            if (d == -1)
            {
                if (c == '=') break;
                continue;
            }
            val = (val << 6) + d;
            valb += 6;
            if (valb >= 0)
            {
                out.push_back(static_cast<char>((val >> valb) & 0xFF));
                valb -= 8;
            }
        }
        return out;
    }

    inline bool GenRandomBytes(size_t count, std::string& outRaw)
    {
        outRaw.resize(count);
        if (count == 0)
            return true;
        return BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(outRaw.data()),
            static_cast<ULONG>(count), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
    }

    inline std::string BytesToHexLower(const std::vector<uint8_t>& bytes)
    {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(bytes.size() * 2);
        for (uint8_t b : bytes)
        {
            out.push_back(kHex[b >> 4]);
            out.push_back(kHex[b & 0x0F]);
        }
        return out;
    }

    inline bool ComputeHashHex(const std::string& data, const std::string& algoName, std::string& outHex)
    {
        std::string lower = algoName;
        std::transform(lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        // Windows CNG has no SHA3 provider on most Windows 10/11 builds, so these go
        // through our own standalone Keccak implementation (Sha3.hpp) instead of BCrypt.
        if (lower == "sha3-224" || lower == "sha3_224") { outHex = BytesToHexLower(Sha3::Sha3_224(data)); return true; }
        if (lower == "sha3-256" || lower == "sha3_256") { outHex = BytesToHexLower(Sha3::Sha3_256(data)); return true; }
        if (lower == "sha3-384" || lower == "sha3_384") { outHex = BytesToHexLower(Sha3::Sha3_384(data)); return true; }
        if (lower == "sha3-512" || lower == "sha3_512") { outHex = BytesToHexLower(Sha3::Sha3_512(data)); return true; }

        LPCWSTR algId = nullptr;
        if (lower == "sha256" || lower == "sha-256") algId = BCRYPT_SHA256_ALGORITHM;
        else if (lower == "sha384" || lower == "sha-384") algId = BCRYPT_SHA384_ALGORITHM;
        else if (lower == "sha512" || lower == "sha-512") algId = BCRYPT_SHA512_ALGORITHM;
        else if (lower == "sha1" || lower == "sha-1") algId = BCRYPT_SHA1_ALGORITHM;
        else if (lower == "md5") algId = BCRYPT_MD5_ALGORITHM;
        else return false;

        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_HASH_HANDLE hHash = nullptr;
        if (BCryptOpenAlgorithmProvider(&hAlg, algId, nullptr, 0) != 0)
            return false;

        DWORD hashLen = 0;
        DWORD objLen = 0;
        DWORD cbData = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0) != 0 ||
            BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0) != 0)
        {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            return false;
        }

        std::vector<uint8_t> obj(objLen);
        std::vector<uint8_t> digest(hashLen);
        bool ok = false;
        if (BCryptCreateHash(hAlg, &hHash, obj.data(), objLen, nullptr, 0, 0) == 0)
        {
            if (BCryptHashData(hHash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                static_cast<ULONG>(data.size()), 0) == 0 &&
                BCryptFinishHash(hHash, digest.data(), hashLen, 0) == 0)
            {
                outHex = BytesToHexLower(digest);
                ok = true;
            }
            BCryptDestroyHash(hHash);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return ok;
    }

    inline bool AesCrypt(
        bool encrypt,
        const std::string& input,
        const std::string& rawKey,
        const std::string& rawIv,
        const std::string& mode,
        std::string& outData)
    {
        std::string m = mode;
        std::transform(m.begin(), m.end(), m.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (m.empty()) m = "cbc";

        LPCWSTR chainMode = nullptr;
        if (m == "cbc") chainMode = BCRYPT_CHAIN_MODE_CBC;
        else if (m == "ecb") chainMode = BCRYPT_CHAIN_MODE_ECB;
        else return false;

        std::string key = rawKey;
        if (key.size() != 16 && key.size() != 24 && key.size() != 32)
        {
            key.resize(32, '\0');
        }

        BCRYPT_ALG_HANDLE hAlg = nullptr;
        if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0)
            return false;

        if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(chainMode)),
            static_cast<ULONG>((std::wcslen(chainMode) + 1) * sizeof(wchar_t)), 0) != 0)
        {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            return false;
        }

        DWORD objLen = 0, cbData = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0) != 0)
        {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            return false;
        }

        std::vector<uint8_t> keyObj(objLen);
        BCRYPT_KEY_HANDLE hKey = nullptr;
        if (BCryptGenerateSymmetricKey(hAlg, &hKey, keyObj.data(), objLen,
            reinterpret_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0) != 0)
        {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            return false;
        }

        std::vector<uint8_t> ivBuf;
        PUCHAR ivPtr = nullptr;
        ULONG ivLen = 0;
        if (m == "cbc")
        {
            ivBuf.assign(16, 0);
            std::memcpy(ivBuf.data(), rawIv.data(), (std::min)(rawIv.size(), size_t{ 16 }));
            ivPtr = ivBuf.data();
            ivLen = 16;
        }

        ULONG outLen = 0;
        NTSTATUS st = encrypt
            ? BCryptEncrypt(hKey, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),
                static_cast<ULONG>(input.size()), nullptr, ivPtr, ivLen, nullptr, 0, &outLen, BCRYPT_BLOCK_PADDING)
            : BCryptDecrypt(hKey, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),
                static_cast<ULONG>(input.size()), nullptr, ivPtr, ivLen, nullptr, 0, &outLen, BCRYPT_BLOCK_PADDING);

        bool ok = false;
        if (st == 0)
        {
            if (m == "cbc")
            {
                ivBuf.assign(16, 0);
                std::memcpy(ivBuf.data(), rawIv.data(), (std::min)(rawIv.size(), size_t{ 16 }));
            }
            outData.resize(outLen);
            st = encrypt
                ? BCryptEncrypt(hKey, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),
                    static_cast<ULONG>(input.size()), nullptr, ivPtr, ivLen,
                    reinterpret_cast<PUCHAR>(outData.data()), outLen, &outLen, BCRYPT_BLOCK_PADDING)
                : BCryptDecrypt(hKey, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),
                    static_cast<ULONG>(input.size()), nullptr, ivPtr, ivLen,
                    reinterpret_cast<PUCHAR>(outData.data()), outLen, &outLen, BCRYPT_BLOCK_PADDING);
            if (st == 0)
            {
                outData.resize(outLen);
                ok = true;
            }
        }

        BCryptDestroyKey(hKey);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return ok;
    }
}
