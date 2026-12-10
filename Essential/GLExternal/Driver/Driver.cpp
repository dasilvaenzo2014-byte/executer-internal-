#include "Driver.hpp"
#include <filesystem>

// Walks upward from startDir (up to maxDepth ancestors) looking for fileName directly
// in a folder, in a "Build" subfolder of it, or in an "internal\Build" subfolder of it.
// Fixed relative paths (exeDir/../../internal/Build/...) broke the moment the repo was
// extracted with an extra level of nesting (GLExternal-main\GLExternal-main\...), which
// is exactly what happened here: PhantomKiller.sys sat in the repo's top-level Build\
// folder, two levels above the project's own GLExternal\Build\ output directory, and no
// fixed candidate reached it. This walk is independent of how deep the repo happens to
// be nested.
static std::filesystem::path FindDriverFile(const std::filesystem::path& startDir, const char* fileName, int maxDepth = 6)
{
    std::filesystem::path dir = startDir;
    for (int depth = 0; depth < maxDepth; ++depth)
    {
        std::error_code ec;
        std::filesystem::path direct = dir / fileName;
        if (std::filesystem::exists(direct, ec))
            return direct;

        std::filesystem::path buildSub = dir / "Build" / fileName;
        if (std::filesystem::exists(buildSub, ec))
            return buildSub;

        std::filesystem::path internalBuild = dir / "internal" / "Build" / fileName;
        if (std::filesystem::exists(internalBuild, ec))
            return internalBuild;

        std::filesystem::path parent = dir.parent_path();
        if (parent == dir)
            break;
        dir = parent;
    }
    return {};
}

bool CDriver::LoadKernelDriver()
{
    char exePath[MAX_PATH]{};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();

    std::filesystem::path driverPath = FindDriverFile(exeDir, "PhantomKiller.sys");
    if (driverPath.empty())
        driverPath = FindDriverFile(std::filesystem::current_path(), "PhantomKiller.sys");

    if (driverPath.empty())
    {
        Logger()->Error("LoadKernelDriver: PhantomKiller.sys not found walking up from the exe directory or the current directory (checked each ancestor, its Build\\ subfolder, and its internal\\Build\\ subfolder).");
        return false;
    }
    Logger()->Debug("LoadKernelDriver: using driver file " + driverPath.string());

    SC_HANDLE scm = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm)
    {
        Logger()->Error("LoadKernelDriver: OpenSCManagerA failed, err=" + std::to_string(GetLastError()) + " (run as Administrator).");
        return false;
    }

    SC_HANDLE service = OpenServiceA(scm, "PhantomKiller", SERVICE_ALL_ACCESS);
    if (!service)
    {
        service = CreateServiceA(
            scm, "PhantomKiller", "PhantomKiller",
            SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
            SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
            driverPath.string().c_str(),
            nullptr, nullptr, nullptr, nullptr, nullptr
        );
        if (!service)
        {
            Logger()->Error("LoadKernelDriver: CreateServiceA failed, err=" + std::to_string(GetLastError()) + " path=" + driverPath.string());
        }
    }
    if (!service)
    {
        CloseServiceHandle(scm);
        return false;
    }

    bool ok = true;
    if (!StartServiceA(service, 0, nullptr))
    {
        DWORD err = GetLastError();
        if (err != ERROR_SERVICE_ALREADY_RUNNING)
        {
            ok = false;
            // ERROR_INVALID_IMAGE_HASH (577) / ERROR_DRIVER_BLOCKED (1275) here almost
            // always means Driver Signature Enforcement rejected PhantomKiller.sys
            // (unsigned/self-signed, Secure Boot on, Test Mode off) — this service API
            // enforces signature checks, unlike the kdmapper path used for inject.sys.
            Logger()->Error("LoadKernelDriver: StartServiceA failed, err=" + std::to_string(err) +
                             (err == 577 ? " (ERROR_INVALID_IMAGE_HASH: driver signature rejected - enable Test Mode / disable Secure Boot / sign the driver)" :
                              err == 1275 ? " (ERROR_DRIVER_BLOCKED: blocked by policy, e.g. Memory Integrity / HVCI)" :
                              err == 5 ? " (ERROR_ACCESS_DENIED: run as Administrator)" : ""));
        }
    }

    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    return ok;
}

void CDriver::Initialize(DWORD RobloxPid)
{
    if (this->RobloxHandle)
    {
        CloseHandle(this->RobloxHandle);
        this->RobloxHandle = nullptr;
    }

    if (RobloxPid != 0)
    {
        HANDLE handle = OpenProcess(PROCESS_ALL_ACCESS, FALSE, RobloxPid);
        if (!handle)
        {
            return;
        }
        this->RobloxHandle = handle;
    }
    else
    {
        return;
    }
}
