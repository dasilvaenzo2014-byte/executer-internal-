while (not game:IsLoaded()) do task['wait'](0.5) end

if game:GetService('CoreGui'):FindFirstChild('GLExternal_Holder') then return end

warn('Loaded GLExternal, made by Glosaryyy: [https://discord.gg/xDB7phZtxk]')

local CoreGui = game:GetService('CoreGui')
local RunService = game:GetService('RunService')
local RobloxGui = CoreGui:FindFirstChild('RobloxGui')
local Modules = RobloxGui:FindFirstChild('Modules')

local ScriptsHolder = Instance['new']('ObjectValue', CoreGui)
ScriptsHolder['Name'] = 'GLExternal_Holder'

local ogetfenv = getfenv
local orequire = require
local oxpcall = xpcall
local otable = table
local odebug = debug
local ogame = game
local ocoroutine = coroutine
local ostring = string

local Blacklist = {
	['Common'] = true, ['Settings'] = true, ['PlayerList'] = true, ['InGameMenu'] = true,
	['PublishAssetPrompt'] = true, ['TopBar'] = true, ['InspectAndBuy'] = true,
	['VoiceChat'] = true, ['Chrome'] = true, ['PurchasePrompt'] = true, ['VR'] = true,
	['EmotesMenu'] = true, ['FTUX'] = true, ['TrustAndSafety'] = true
}

local SourceModules = {}
for _, Script in ipairs(Modules:GetDescendants()) do
	if Script['ClassName'] == 'ModuleScript' and not Blacklist[Script['Name']] then
		local BlacklistedParent = false
		for BlockedName in pairs(Blacklist) do
			local BlockedChild = Modules:FindFirstChild(BlockedName)
			if BlockedChild and Script:IsDescendantOf(BlockedChild) then
				BlacklistedParent = true
				break
			end
		end
		if not BlacklistedParent then
			otable['insert'](SourceModules, Script)
		end
	end
end

-- Pool of freshly-cloned, never-require()'d ModuleScripts parented directly under
-- ScriptsHolder, so GLExternal.exe can find one externally (ScriptsHolder's children),
-- write its payload bytecode into it, then point ScriptsHolder.Value at it. Because
-- require() on a Roblox ModuleScript caches its result permanently per-instance, every
-- pool clone MUST stay un-require()'d until the external tool has actually claimed it
-- and written a payload — that's what guarantees the very first require() call (below)
-- reads the freshly written payload instead of the original game module's own code.
local PoolTarget = 3

local function TopUpPool()
	if #SourceModules == 0 then
		return
	end
	local haveCount = #ScriptsHolder:GetChildren()
	while haveCount < PoolTarget do
		local Source = SourceModules[math.random(1, #SourceModules)]
		local Clone = Source:Clone()
		if not Clone then
			break
		end
		Clone['Name'] = 'Arctic'
		Clone['Parent'] = ScriptsHolder
		haveCount = haveCount + 1
	end
end

task['spawn'](function() -- Env
	local genv = ogetfenv(0)

	genv['getgenv'] = function()
		return ogetfenv(0)
	end

	-- newcclosure: wrap a Lua closure so it appears as a C closure
	genv['newcclosure'] = function(closure)
		local _iscclosure = genv['iscclosure']
		if _iscclosure and _iscclosure(closure) then
			return closure
		end

		local wrapped = ocoroutine['wrap'](function(...)
			local args = {...}
			while true do
				args = { ocoroutine['yield'](closure(otable['unpack'](args))) }
			end
		end)

		return wrapped
	end

	genv['isreadonly'] = function(tble)
		return otable['isfrozen'](tble)
	end

	genv['iscclosure'] = function(closure)
		return odebug['info'](closure, 's') == '[C]'
	end

	genv['islclosure'] = function(closure)
		return not genv['iscclosure'](closure)
	end

	genv['isexecutorclosure'] = function(closure)
		if genv['iscclosure'](closure) then
			local name = odebug['info'](closure, 'n')
			return name == '' or name == nil
		end
		return true
	end

	genv['getinstances'] = function()
		local instances = {}
		for _, instance in ipairs(ogame:GetDescendants()) do
			otable['insert'](instances, instance)
		end
		return instances
	end

	genv['getscripts'] = function()
		local scripts = {}
		for _, instance in ipairs(genv['getinstances']()) do
			if instance:IsA('LocalScript') or instance:IsA('ModuleScript') then
				otable['insert'](scripts, instance)
			end
		end
		return scripts
	end

	genv['gethui'] = function()
		return CoreGui
	end

	genv['isscriptable'] = function(object, property)
		local dummy = function(result)
			return result
		end
		local success, result = oxpcall(object['GetPropertyChangedSignal'], dummy, object, property)
		if not success then
			success = not ostring['find'](tostring(result), 'scriptable property', nil, true)
		end
		return success
	end
end)

TopUpPool()

task['spawn'](function()
	while true do
		TopUpPool()
		task['wait'](1)
	end
end)

RunService['RenderStepped']:Connect(function()
	local Target = ScriptsHolder['Value']
	if not Target then
		return
	end

	-- Claim it immediately so this slot can never be processed twice (e.g. if two
	-- frames somehow overlap), and so a fresh require() always sees a clean nil until
	-- the external tool sets a new target.
	ScriptsHolder['Value'] = nil

	local Success, Returned = pcall(function()
		return orequire(Target)
	end)

	if Success and type(Returned) == 'table' and Returned['GL-Execution'] and typeof(Returned['GL-Execution']) == 'function' then
		task['spawn'](setfenv(Returned['GL-Execution'], ogetfenv()))
	end

	if Target and Target['Parent'] then
		Target:Destroy()
	end
end)

return {}
