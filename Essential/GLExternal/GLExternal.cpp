#include "Includes.h"

#include "Driver/Driver.hpp"
#include "Roblox/Processes.hpp"
#include "Roblox/Offsets.hpp"
#include "Roblox/Communication/Communication.hpp"
#include "Roblox/Utils/Compressing.h"
#include <fstream>
#include <sstream>
#include <atomic>

uintptr_t HyperionBase;
static HMODULE s_moduleHandle = nullptr;
static std::atomic<bool> s_shouldStop{ false };
static std::atomic<bool> s_isReady{ false };

static std::string LoadEnvironmentLua(const std::filesystem::path& exeDir)
{
    const std::filesystem::path candidates[] = {
        exeDir / "Environment.lua",
        exeDir / ".." / "GLExternal" / "Environment.lua",
        exeDir / ".." / ".." / "GLExternal" / "Environment.lua",
        std::filesystem::current_path() / "Environment.lua",
        std::filesystem::current_path() / "GLExternal" / "Environment.lua",
    };

    for (const auto& p : candidates)
    {
        std::error_code ec;
        if (std::filesystem::exists(p, ec))
        {
            std::ifstream f(p);
            if (f.is_open())
            {
                std::ostringstream ss;
                ss << f.rdbuf();
                return ss.str();
            }
        }
    }
    return {};
}

static RobloxInstance s_bootstrappedModule{};

static BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT)
    {
        if (s_bootstrappedModule.Valid(true))
            s_bootstrappedModule.RestoreBytecode();
    }
    return FALSE;
}

static bool InjectEnvironmentBytecode(RobloxInstance& dataModel, const std::string& envSource)
{
    if (envSource.empty())
    {
        Logger()->Error("Environment.lua is empty or missing!");
        return false;
    }

    auto coreGui = dataModel.FindFirstChildOfClass("CoreGui");
    if (coreGui.Valid(true) && coreGui.FindFirstChild("GLExternal_Holder").Valid(true))
    {
        Logger()->Debug("GLExternal_Holder already active!");
        return true;
    }

    RobloxInstance targetModule{};
    RobloxInstance helpModule{};
    std::string triggerHint = "Open ESC -> Help (or People -> Inspect) in Roblox to activate!";

    // Prefer RobloxGui.Modules.InspectAndBuy and Settings.Pages.Help (lazy-loaded on demand)
    if (coreGui.Valid(true))
    {
        auto robloxGui = coreGui.FindFirstChild("RobloxGui");
        if (robloxGui.Valid(true))
        {
            auto modules = robloxGui.FindFirstChild("Modules");
            if (modules.Valid(true))
            {
                auto inspectAndBuy = modules.FindFirstChild("InspectAndBuy");
                if (inspectAndBuy.Valid(true))
                {
                    auto comps = inspectAndBuy.FindFirstChild("Components");
                    if (comps.Valid(true))
                    {
                        auto ib = comps.FindFirstChild("InspectAndBuy");
                        if (ib.Valid(true) && ib.ClassName() == "ModuleScript")
                            targetModule = ib;
                    }
                    if (!targetModule.Valid(true))
                        targetModule = inspectAndBuy.FindFirstChildOfClass("ModuleScript");
                }

                auto settings = modules.FindFirstChild("Settings");
                if (settings.Valid(true))
                {
                    auto pages = settings.FindFirstChild("Pages");
                    if (pages.Valid(true))
                    {
                        auto help = pages.FindFirstChild("Help");
                        if (help.Valid(true) && help.ClassName() == "ModuleScript")
                        {
                            helpModule = help;
                            if (!targetModule.Valid(true))
                                targetModule = help;
                        }
                    }
                }
            }
        }
    }

    // Fallback to CorePackages Jest ModuleScript
    if (!targetModule.Valid(true))
    {
        auto corePackages = dataModel.FindFirstChild("CorePackages");
        if (corePackages.Valid(true))
        {
            auto packages = corePackages.FindFirstChild("Packages");
            if (packages.Valid(true))
            {
                auto index = packages.FindFirstChild("_Index");
                if (index.Valid(true))
                {
                    for (auto& pkg : index.GetChildren())
                    {
                        if (pkg.Name().find("Jest") != std::string::npos)
                        {
                            auto inner = pkg.FindFirstChildOfClass("Folder");
                            if (inner.Valid(true))
                            {
                                auto mod = inner.FindFirstChildOfClass("ModuleScript");
                                if (mod.Valid(true))
                                {
                                    targetModule = mod;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (!targetModule.Valid(true))
    {
        Logger()->Error("Could not find target ModuleScript to bootstrap Environment.lua.");
        return false;
    }

    const std::string compiled = LuauCompress::ZstdCompress(LuauCompress::Compile(envSource));
    targetModule.SetBytecode(compiled);
    s_bootstrappedModule = targetModule;
    Logger()->Debug("Bootstrapped Environment.lua into ModuleScript: " + targetModule.Name());
    if (helpModule.Valid(true) && helpModule.Self != targetModule.Self)
    {
        helpModule.SetBytecode(compiled);
        Logger()->Debug("Also bootstrapped Environment.lua into ModuleScript: " + helpModule.Name());
    }
    Logger()->Debug(triggerHint);
    return true;
}

static int RunExternalMain()
{
#ifndef GLEXTERNAL_DLL
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    system("cls");
    SetConsoleTitleA("GLExternal: Waiting...");
#endif

    if (Driver->LoadKernelDriver())
        Logger()->Debug("Driver service 'PhantomKiller' active.");
    else
        Logger()->Debug("PhantomKiller.sys not loaded (continuing with usermode handle).");

    DWORD RobloxProcessId = Processes()->GetRobloxPID();
    while (!RobloxProcessId && !s_shouldStop.load())
    {
#ifndef GLEXTERNAL_DLL
        system("cls");
#endif
        Logger()->Error("Roblox isn't open!");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        RobloxProcessId = Processes()->GetRobloxPID();
    }
    if (s_shouldStop.load())
        return 0;

    Logger()->Debug("Roblox PID: " + std::to_string(RobloxProcessId));

    uintptr_t HyperionAddress = Processes()->GetHyperionBase(RobloxProcessId);
    if (!HyperionAddress)
    {
        Logger()->Error("Error getting Roblox hyperion base!");
#ifndef GLEXTERNAL_DLL
        Logger()->WaitAndClose();
#endif
        return 0;
    }

    HyperionBase = HyperionAddress;
    Logger()->Debug("Hyperion base: 0x" + [](uintptr_t v) { std::ostringstream s; s << std::hex << v; return s.str(); }(HyperionAddress));

    for (int attempt = 0; attempt < 50 && !s_shouldStop.load(); ++attempt)
    {
        Driver->Initialize(RobloxProcessId);
        if (Driver->GetRobloxHandle())
            break;

        if (!Processes()->GetRobloxPID())
        {
            Logger()->Error("Roblox closed!");
#ifndef GLEXTERNAL_DLL
            Logger()->WaitAndClose();
#endif
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!Driver->GetRobloxHandle())
    {
        Logger()->Error("Failed to open Roblox process handle. Run as Administrator.");
#ifndef GLEXTERNAL_DLL
        Logger()->WaitAndClose();
#endif
        return 0;
    }

    Logger()->Debug("Waiting for DataModel (join a game)...");
    RobloxInstance DataModel{};
    while (!DataModel.Valid(false) && !s_shouldStop.load())
    {
        if (!Processes()->GetRobloxPID())
        {
            Logger()->Error("Roblox closed!");
#ifndef GLEXTERNAL_DLL
            Logger()->WaitAndClose();
#endif
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        DataModel = Instance()->GetDataModel();
    }
    if (s_shouldStop.load())
        return 0;
    Logger()->Debug("DataModel: 0x" + [](uintptr_t v) { std::ostringstream s; s << std::hex << v; return s.str(); }(DataModel.Self));

    char exePath[MAX_PATH]{};
    GetModuleFileNameA(s_moduleHandle, exePath, MAX_PATH);
    std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();

    const std::string envSource = LoadEnvironmentLua(exeDir);
    InjectEnvironmentBytecode(DataModel, envSource);

    Bridge()->Initialize();
    s_isReady.store(true);

#ifndef GLEXTERNAL_DLL
    SetConsoleTitleA("GLExternal: Ready! (Pure External Mode)");
#endif
    Logger()->Debug("HTTP Bridge listening on http://127.0.0.1:7646/GLExecutor_ExecuteRequest (requires X-GL-Token header, see %LOCALAPPDATA%\\GLExecutor\\bridge.token)");
    Logger()->Debug("Open GLInterface.exe to send and execute Luau scripts.");

    bool restoredBootstrap = false;
    while (Processes()->GetRobloxPID() && !s_shouldStop.load())
    {
        if (!restoredBootstrap && s_bootstrappedModule.Valid(true))
        {
            auto coreGui = DataModel.FindFirstChildOfClass("CoreGui");
            if (coreGui.Valid(true) && coreGui.FindFirstChild("GLExternal_Holder").Valid(true))
            {
                s_bootstrappedModule.RestoreBytecode();
                restoredBootstrap = true;
                Logger()->Debug("Environment.lua loaded! Restored original ModuleScript bytecode (crash-safe).");
            }
        }
        Sleep(1000);
    }

    s_isReady.store(false);
    if (s_bootstrappedModule.Valid(true))
        s_bootstrappedModule.RestoreBytecode();

#ifndef GLEXTERNAL_DLL
    Logger()->WaitAndClose();
#endif
    return 0;
}

#ifdef GLEXTERNAL_DLL
static HANDLE s_workerThread = nullptr;

static DWORD WINAPI DllWorkerThread(LPVOID)
{
    RunExternalMain();
    return 0;
}

extern "C" __declspec(dllexport) void StartGLExternal()
{
    if (!s_workerThread)
    {
        s_shouldStop.store(false);
        s_isReady.store(false);
        s_workerThread = CreateThread(nullptr, 0, DllWorkerThread, nullptr, 0, nullptr);
    }
}

extern "C" __declspec(dllexport) void StopGLExternal()
{
    s_shouldStop.store(true);
    s_isReady.store(false);
    if (s_workerThread)
    {
        WaitForSingleObject(s_workerThread, 3000);
        CloseHandle(s_workerThread);
        s_workerThread = nullptr;
    }
}

extern "C" __declspec(dllexport) int IsGLExternalReady()
{
    return s_isReady.load() ? 1 : 0;
}

extern "C" __declspec(dllexport) int ExecuteScript(const char* source)
{
    if (!s_isReady.load() || !source || !*source)
        return 0;
    try
    {
        Execute(std::string(source));
        return 1;
    }
    catch (...)
    {
        return 0;
    }
}

extern "C" __declspec(dllexport) void SetGLExternalLogCallback(GLExternalLogCallback cb)
{
    GLExternalSetLogCallback(cb);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH)
    {
        s_moduleHandle = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    else if (ul_reason_for_call == DLL_PROCESS_DETACH)
    {
        s_shouldStop.store(true);
        s_isReady.store(false);
    }
    return TRUE;
}
#else
int main()
{
    return RunExternalMain();
}
#endif
