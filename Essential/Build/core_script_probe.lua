-- Testing a real, documented-but-internal Roblox method: ScriptContext.AddCoreScriptLocal(name, parent).
-- Publicly known (via community exploit writeups) to create a genuine elevated CoreScript instance and
-- raise identity to 8 for real, through the official API -- unlike our own native struct pokes, which
-- demonstrably don't produce real SecurityCapabilities. Just testing whether the CALL ITSELF succeeds
-- from our execution context; not touching anything else yet.
local lines = {}

local okSvc, scriptContext = pcall(function()
    return game:GetService("ScriptContext")
end)
table.insert(lines, "GetService(ScriptContext) ok=" .. tostring(okSvc) .. " result=" .. tostring(scriptContext))

if okSvc and scriptContext then
    local okCall, err = pcall(function()
        scriptContext:AddCoreScriptLocal("CoreScripts/ProximityPrompt", workspace)
    end)
    table.insert(lines, "AddCoreScriptLocal ok=" .. tostring(okCall) .. " err=" .. tostring(err))
end

writefile("core_script_probe.txt", table.concat(lines, "\n"))
print("core_script_probe.txt: " .. table.concat(lines, " | "))
