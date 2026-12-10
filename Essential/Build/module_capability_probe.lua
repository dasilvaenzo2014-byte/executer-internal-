-- v2: last run failed BEFORE reaching the capability question -- require() itself
-- refused with "Cannot require a non-RobloxScript module from a RobloxScript".
-- Our script runs at identity 8 (RobloxScript tier); the game's own ModuleScripts
-- are ordinary tier, so require() blocks the tier mismatch outright. Testing here
-- whether dropping to identity 3 (ordinary LocalScript tier, same as every normal
-- game script) lets the require() through, and what capabilities that tier gets.
local lines = {}

if setthreadidentity then
    setthreadidentity(3)
    table.insert(lines, "set identity to 3, readback=" .. tostring(getthreadidentity and getthreadidentity() or "n/a"))
else
    table.insert(lines, "setthreadidentity not available")
end

local mods = getloadedmodules()
table.insert(lines, "loaded modules found=" .. tostring(#mods))
__gl_s(mods)
local chosen = __gl_f()

if not chosen then
    table.insert(lines, "no unused ModuleScript found")
    writefile("module_probe.txt", table.concat(lines, "\n"))
else
    __gl_src([[
        local lines2 = {}
        local ok, current = pcall(function() return SecurityCapabilities.fromCurrent() end)
        table.insert(lines2, "module fromCurrent ok=" .. tostring(ok))
        if ok and current then
            local names = {"Players", "CreateInstances", "Basic", "Network", "AccessOutsideWrite"}
            for _, n in ipairs(names) do
                local okC, has = pcall(function() return current:Contains(Enum.SecurityCapability[n]) end)
                table.insert(lines2, n .. " = " .. tostring(has) .. " (checked=" .. tostring(okC) .. ")")
            end
        else
            table.insert(lines2, "error: " .. tostring(current))
        end
        local okPlayers, playersResult = pcall(function()
            return game:GetService("Players").LocalPlayer ~= nil
        end)
        table.insert(lines2, "GetService(Players).LocalPlayer accessible=" .. tostring(okPlayers) .. " result=" .. tostring(playersResult))
        writefile("module_probe.txt", table.concat(lines2, "\n"))
        print("module_probe.txt written (v2)")
    ]])

    local injected = __gl_m()
    table.insert(lines, "injected=" .. tostring(injected))
    if injected then
        local ok, mod = pcall(require, chosen)
        table.insert(lines, "require ok=" .. tostring(ok) .. " result=" .. tostring(mod))
        if ok and mod and mod.f then
            local okCall, err = pcall(mod.f)
            table.insert(lines, "mod.f() ok=" .. tostring(okCall) .. " err=" .. tostring(err))
        end
        if not ok then
            -- require() itself failed again -- __gl_src's body never ran, so write
            -- our own diagnostic instead of leaving module_probe.txt stale/missing.
            writefile("module_probe.txt", table.concat(lines, "\n"))
        end
    else
        writefile("module_probe.txt", table.concat(lines, "\n"))
    end
end

print("done: " .. table.concat(lines, " | "))
