#pragma once

#include "../Instance/Instance.hpp"
#include "Compressing.h"


static void Execute(std::string Source) {
    auto DataModel = Instance()->GetDataModel();
    if (!DataModel.Valid(true))
    {
        Logger()->Error("Error getting DataModel on execution!");
        return;
    }

    auto CoreGui = DataModel.FindFirstChildOfClass("CoreGui");
    if (!CoreGui.Valid(true))
    {
        Logger()->Error("Error getting CoreGui on execution!");
        return;
    }

    auto ScriptsHolder = CoreGui.WaitForChild("GLExternal_Holder", 30);
    if (!ScriptsHolder.Valid(true))
    {
        Logger()->Error("Error getting ScriptsHolder on execution!");
        return;
    }

    // Environment.lua keeps a small pool of freshly-cloned, never-require()'d
    // ModuleScripts parented directly under ScriptsHolder. We claim one, write our
    // payload into it (guaranteed to be the first bytecode that module ever had), then
    // point ScriptsHolder.Value at it ourselves so Lua's require() on the very first
    // call reads our payload instead of whatever the pool clone's own cached result
    // would otherwise have been.
    RobloxInstance Target{};
    for (int attempt = 0; attempt < 200; ++attempt)
    {
        for (auto& Child : ScriptsHolder.GetChildren())
        {
            if (Child.Valid(true) && Child.ClassName() == "ModuleScript")
            {
                Target = Child;
                break;
            }
        }
        if (Target.Valid(true))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!Target.Valid(true))
    {
        Logger()->Error("Error getting an available execution slot on execution (pool empty, give Environment.lua a moment to replenish it)!");
        return;
    }

    Target.SetBytecode(LuauCompress::ZstdCompress(LuauCompress::Compile("return {['GL-Execution'] = function(...)\n" + Source + "\nend}")));
    Target.RemoveCoreDetections();
    ScriptsHolder.SetObjectValue(Target);
}
