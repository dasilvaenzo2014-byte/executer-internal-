#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace SandboxFs
{
    namespace fs = std::filesystem;

    inline fs::path GetWorkspaceRoot()
    {
        static fs::path s_root = []() {
            char dllPath[MAX_PATH]{};
            HMODULE hm = nullptr;
            GetModuleHandleExA(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(&GetWorkspaceRoot),
                &hm);
            DWORD n = GetModuleFileNameA(hm, dllPath, MAX_PATH);
            fs::path base = (n > 0) ? fs::path(dllPath).parent_path() : fs::current_path();
            fs::path ws = base / "workspace";
            std::error_code ec;
            fs::create_directories(ws, ec);
            fs::path can = fs::weakly_canonical(ws, ec);
            return ec ? ws.lexically_normal() : can;
        }();
        return s_root;
    }

    inline bool IsReservedWindowsName(const std::string& segment)
    {
        if (segment.empty())
            return false;
        std::string upper;
        upper.reserve(segment.size());
        for (char c : segment)
        {
            if (c == '.') break;
            upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
        static const char* const kReserved[] = {
            "CON","PRN","AUX","NUL",
            "COM1","COM2","COM3","COM4","COM5","COM6","COM7","COM8","COM9",
            "LPT1","LPT2","LPT3","LPT4","LPT5","LPT6","LPT7","LPT8","LPT9"
        };
        for (const char* r : kReserved)
        {
            if (upper == r)
                return true;
        }
        return false;
    }

    constexpr size_t kMaxFileBytes = 32ULL * 1024ULL * 1024ULL;

    inline bool IsDangerousExtension(const fs::path& p)
    {
        std::string ext = p.extension().string();
        for (char& c : ext)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        static const char* const kBlockedExts[] = {
            ".exe", ".dll", ".sys", ".scr", ".bat", ".cmd",
            ".ps1", ".psm1", ".psd1", ".vbs", ".vbe", ".js", ".jse",
            ".wsf", ".wsh", ".hta", ".msi", ".msp", ".com", ".pif",
            ".lnk", ".reg", ".cpl", ".jar", ".py", ".vb", ".msc",
            ".inf", ".scf", ".url", ".appref-ms", ".library-ms"
        };
        for (const char* b : kBlockedExts)
        {
            if (ext == b)
                return true;
        }
        return false;
    }

    inline bool PathStaysInsideRoot(const std::string& candidateStr, const std::string& rootStr)
    {
        if (candidateStr.size() < rootStr.size())
            return false;
        for (size_t i = 0; i < rootStr.size(); ++i)
        {
            if (std::tolower(static_cast<unsigned char>(candidateStr[i])) !=
                std::tolower(static_cast<unsigned char>(rootStr[i])))
            {
                return false;
            }
        }
        return candidateStr.size() == rootStr.size() || candidateStr[rootStr.size()] == '/';
    }

    inline bool ResolveSafe(const std::string& rawRel, fs::path& outPath, std::string& outErr)
    {
        if (rawRel.empty())
        {
            outPath = GetWorkspaceRoot();
            return true;
        }

        for (unsigned char ch : rawRel)
        {
            if (ch < 0x20 || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|')
            {
                outErr = "invalid path characters";
                return false;
            }
        }

        std::string clean = rawRel;
        std::replace(clean.begin(), clean.end(), '\\', '/');
        if (clean.size() >= 2 && clean[0] == '/' && clean[1] == '/')
        {
            outErr = "UNC path not permitted";
            return false;
        }
        while (!clean.empty() && clean.front() == '/')
            clean.erase(clean.begin());

        fs::path root = GetWorkspaceRoot();
        fs::path candidate = root;

        size_t pos = 0;
        while (pos <= clean.size())
        {
            size_t next = clean.find('/', pos);
            std::string seg = (next == std::string::npos) ? clean.substr(pos) : clean.substr(pos, next - pos);
            if (!seg.empty() && seg != ".")
            {
                if (seg == ".." || seg.back() == ' ' || seg.back() == '.' || IsReservedWindowsName(seg))
                {
                    outErr = "path traversal or reserved filename blocked";
                    return false;
                }
                candidate /= seg;
            }
            if (next == std::string::npos)
                break;
            pos = next + 1;
        }

        std::error_code ec;
        fs::path normalized = candidate.lexically_normal();
        auto rootU8 = root.generic_u8string();
        auto candU8 = normalized.generic_u8string();
        std::string rootStr(rootU8.begin(), rootU8.end());
        std::string candStr(candU8.begin(), candU8.end());

        if (!PathStaysInsideRoot(candStr, rootStr))
        {
            outErr = "path escapes workspace";
            return false;
        }

        // Walk upward to the nearest existing ancestor so creating a new file
        // inside a symlink/junction directory cannot bypass canonicalization.
        fs::path probe = normalized;
        while (!probe.empty() && !fs::exists(probe, ec))
        {
            if (probe == root)
                break;
            fs::path parent = probe.parent_path();
            if (parent == probe)
                break;
            probe = parent;
        }

        if (fs::exists(probe, ec))
        {
            fs::path realPath = fs::weakly_canonical(probe, ec);
            if (ec)
            {
                outErr = ec.message();
                return false;
            }
            auto realU8 = realPath.generic_u8string();
            std::string realStr(realU8.begin(), realU8.end());
            if (!PathStaysInsideRoot(realStr, rootStr))
            {
                outErr = "symlink escape blocked";
                return false;
            }
        }

        outPath = normalized;
        return true;
    }

    inline bool ReadFile(const std::string& rel, std::string& outData, std::string& outErr)
    {
        fs::path p;
        if (!ResolveSafe(rel, p, outErr))
            return false;
        std::error_code ec;
        if (!fs::is_regular_file(p, ec))
        {
            outErr = "file not found";
            return false;
        }
        std::ifstream f(p, std::ios::binary | std::ios::ate);
        if (!f)
        {
            outErr = "failed to open file";
            return false;
        }
        std::streamsize sz = f.tellg();
        if (sz < 0) sz = 0;
        if (static_cast<size_t>(sz) > kMaxFileBytes)
        {
            outErr = "file exceeds maximum allowed size";
            return false;
        }
        outData.resize(static_cast<size_t>(sz));
        f.seekg(0, std::ios::beg);
        if (sz > 0 && !f.read(outData.data(), sz))
        {
            outErr = "failed to read file";
            return false;
        }
        return true;
    }

    inline bool WriteFile(const std::string& rel, const std::string& data, bool append, std::string& outErr)
    {
        if (data.size() > kMaxFileBytes)
        {
            outErr = "write exceeds maximum allowed size";
            return false;
        }
        fs::path p;
        if (!ResolveSafe(rel, p, outErr))
            return false;
        if (p == GetWorkspaceRoot())
        {
            outErr = "cannot overwrite workspace root";
            return false;
        }
        if (IsDangerousExtension(p))
        {
            outErr = "dangerous file extension blocked";
            return false;
        }
        std::error_code ec;
        if (p.has_parent_path())
            fs::create_directories(p.parent_path(), ec);
        if (append && fs::exists(p, ec))
        {
            auto existingSize = fs::file_size(p, ec);
            if (!ec && existingSize + data.size() > kMaxFileBytes)
            {
                outErr = "append exceeds maximum allowed file size";
                return false;
            }
        }
        std::ios::openmode mode = std::ios::binary | (append ? std::ios::app : std::ios::trunc);
        std::ofstream f(p, mode);
        if (!f)
        {
            outErr = "failed to open file for write";
            return false;
        }
        if (!data.empty())
            f.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!f)
        {
            outErr = "failed to write file";
            return false;
        }
        return true;
    }

    inline bool IsFile(const std::string& rel)
    {
        fs::path p;
        std::string err;
        if (!ResolveSafe(rel, p, err))
            return false;
        std::error_code ec;
        return fs::is_regular_file(p, ec);
    }

    inline bool IsFolder(const std::string& rel)
    {
        fs::path p;
        std::string err;
        if (!ResolveSafe(rel, p, err))
            return false;
        std::error_code ec;
        return fs::is_directory(p, ec);
    }

    inline bool MakeFolder(const std::string& rel, std::string& outErr)
    {
        fs::path p;
        if (!ResolveSafe(rel, p, outErr))
            return false;
        std::error_code ec;
        fs::create_directories(p, ec);
        if (ec)
        {
            outErr = ec.message();
            return false;
        }
        return true;
    }

    inline bool DelFile(const std::string& rel, std::string& outErr)
    {
        fs::path p;
        if (!ResolveSafe(rel, p, outErr))
            return false;
        std::error_code ec;
        if (!fs::is_regular_file(p, ec))
        {
            outErr = "file does not exist";
            return false;
        }
        if (!fs::remove(p, ec) || ec)
        {
            outErr = ec ? ec.message() : "failed to delete file";
            return false;
        }
        return true;
    }

    inline bool DelFolder(const std::string& rel, std::string& outErr)
    {
        fs::path p;
        if (!ResolveSafe(rel, p, outErr))
            return false;
        if (p == GetWorkspaceRoot())
        {
            outErr = "cannot delete workspace root";
            return false;
        }
        std::error_code ec;
        if (!fs::is_directory(p, ec))
        {
            outErr = "folder does not exist";
            return false;
        }
        fs::remove_all(p, ec);
        if (ec)
        {
            outErr = ec.message();
            return false;
        }
        return true;
    }

    inline bool ListFiles(const std::string& rel, std::vector<std::string>& outEntries, std::string& outErr)
    {
        fs::path dir;
        if (!ResolveSafe(rel, dir, outErr))
            return false;
        std::error_code ec;
        if (!fs::is_directory(dir, ec))
        {
            outErr = "folder does not exist";
            return false;
        }
        fs::path root = GetWorkspaceRoot();
        for (const auto& entry : fs::directory_iterator(dir, ec))
        {
            fs::path relPath = entry.path().lexically_relative(root);
            auto u8 = relPath.generic_u8string();
            outEntries.emplace_back(reinterpret_cast<const char*>(u8.data()), u8.size());
        }
        if (ec)
        {
            outErr = ec.message();
            return false;
        }
        return true;
    }
}
