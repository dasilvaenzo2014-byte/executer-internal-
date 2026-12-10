-- Diagnostic probe for the new Roblox "Script Capabilities" system (SecurityCapabilities
-- datatype / SecurityCapability enum). Pure Lua, read-only, official public API only --
-- no native hooking involved. Run this through the GL menu or the HTTP bridge while
-- Roblox + GLInternal are live, then read workspace/.tests/capability_probe.txt.
local ok, current = pcall(function()
    return SecurityCapabilities.fromCurrent()
end)

local lines = {}
table.insert(lines, "fromCurrent ok=" .. tostring(ok))

if ok and current then
    for i = 0, 52 do
        local capName = Enum.SecurityCapability:GetEnumItems()[i + 1]
        if capName then
            local hasIt = false
            local okContains, result = pcall(function()
                return current:Contains(capName)
            end)
            if okContains then hasIt = result end
            table.insert(lines, string.format("%s (%d) = %s (checked=%s)",
                capName.Name, capName.Value, tostring(hasIt), tostring(okContains)))
        end
    end
else
    table.insert(lines, "error: " .. tostring(current))
end

table.insert(lines, "")
table.insert(lines, "identity=" .. tostring(getthreadidentity and getthreadidentity() or "n/a"))

writefile("capability_probe.txt", table.concat(lines, "\n"))
print("capability_probe.txt written, " .. tostring(#lines) .. " lines")
