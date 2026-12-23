-- A pretend game client, with just what DeskpanelLink calls: runs the addon outside the game and prints
-- every frame its strip shows, as hex. test_frame.py decodes them with the Companion's own parser.
--   lua5.1 test_frame.lua DeskpanelLink/DeskpanelLink.lua [hidden]
-- With "hidden" the character logs in during a fight, the figures hidden before the addon has read them once.
local SECRET = {} -- stands for a value the client hides from addons
function issecretvalue(v) return v == SECRET end

bit = {} -- (Lua 5.1 has no bit library of its own)
local function bits(a, b, f)
    local r, p = 0, 1
    for _ = 1, 32 do
        local x, y = a % 2, b % 2
        if f(x, y) then r = r + p end
        a, b, p = (a - x) / 2, (b - y) / 2, p * 2
    end
    return r
end
function bit.band(a, b) return bits(a, b, function(x, y) return x + y == 2 end) end
function bit.bxor(a, b) return bits(a, b, function(x, y) return x ~= y end) end
function bit.lshift(a, n) return (a * 2 ^ n) % 2 ^ 32 end
function bit.rshift(a, n) return math.floor(a / 2 ^ n) end
function wipe(t) for k in pairs(t) do t[k] = nil end end

-- Frames and textures: every method does nothing, except the few the test reads back.
local scripts, textures = {}, {}
local function widget()
    return setmetatable({}, { __index = function(_, k)
        if k == "SetScript" then return function(self, name, fn) scripts[name] = fn; scripts.frame = self end end
        if k == "CreateTexture" then return function() textures[#textures + 1] = widget(); return textures[#textures] end end
        if k == "SetColorTexture" then return function(self, r, g, b) self.rgb = { r, g, b } end end
        if k == "CreateFontString" then return widget end
        if k == "GetEffectiveScale" then return function() return 1 end end
        if k == "GetStringWidth" or k == "GetStringHeight" then return function() return 0 end end
        return function() end
    end })
end
function CreateFrame() return widget() end
UIParent = widget()

-- The character. hide: nil, "numbers" (in a fight, figures hidden) or "all" (in a fight, everything hidden).
local hide = arg[2] == "hidden" and "numbers" or nil
local PROFS = { [1] = { "Skinning", 241, 300, 0 }, [2] = { "Leatherworking", 212, 225, 15 }, [4] = { "Fishing", 150, 150, 75 },
    [5] = { "Cooking", 178, 225, 0 }, [6] = { "First Aid", 95, 150, 0 } }
local has = { 1, 2, nil, 4, 5, 6 } -- (no third one: the client leaves a gap)
function GetProfessions()
    if hide == "all" then return SECRET, SECRET, SECRET, SECRET, SECRET, SECRET end
    return has[1], has[2], has[3], has[4], has[5], has[6]
end
function GetProfessionInfo(index)
    local p = PROFS[index]
    if hide then return p[1], "icon", SECRET, SECRET, 0, 0, 8167, SECRET end
    return p[1], "icon", p[2], p[3], 0, 0, 8167, p[4]
end
local function hidden(...) if hide then return SECRET, SECRET, SECRET end return ... end
function GetPhysicalScreenSize() return 1920, 1080 end
function UnitName() return "Tester" end
function GetRealmName() return "Realm" end
function UnitLevel() return 48 end
function UnitXP() return 11061 end
function UnitXPMax() return 135100 end
function GetXPExhaustion() return 9226 end
function GetMoney() return 670237 end
function UnitAffectingCombat() return hide ~= nil end
function UnitIsDeadOrGhost() return false end
function IsResting() return false end
function IsMounted() return true end
function UnitOnTaxi() return false end
function HasNewMail() return true end
function IsInInstance() return false, "none" end
function GetRealZoneText() return "Badlands" end
function GetSubZoneText() return "The Dustbowl" end
function GetInventoryItemDurability(slot) if slot == 5 then return 81, 100 end end
function GetInventorySlotInfo() return 0 end
function GetInventoryItemID() return 2515 end
function GetInventoryItemCount() return 1432 end
function UnitStat(_, i) local v = ({ 53, 80, 61, 30, 41 })[i]; return hidden(v, v) end
function UnitAttackPower() return hidden(400, 40, 0) end
function GetCritChance() return (hidden(3.3)) end
function UnitArmor() return hidden(1000, 1210) end
C_Container = {
    GetContainerNumFreeSlots = function(bag) return bag == 0 and 4 or 0, 0 end,
    GetContainerNumSlots = function(bag) return bag == 0 and 16 or 0 end,
    GetContainerItemInfo = function(bag, slot)
        if bag == 0 and slot == 1 then return { itemID = 4304, stackCount = 46, quality = 1, isBound = false } end
    end,
}
C_Item = {
    GetItemInfo = function(id) return id == 4304 and "Thick Leather" or nil end,
    GetItemInfoInstant = function(id) return id, "Trade Goods", "Leather", "", 0, 7, 6 end,
}
Enum, SlashCmdList = {}, {}
LOOT_ITEM_SELF, LOOT_ITEM_SELF_MULTIPLE = "You receive loot: %s.", "You receive loot: %sx%d."
DeskpanelLinkDB = { debug = true } -- the debug box too: its text is built from the same values

dofile(arg[1])
scripts.OnEvent(scripts.frame, "PLAYER_LOGIN")

-- A step: the game runs for a while (the addon looks ten times a second) and every new frame is printed.
local last
local function step(name, seconds)
    print("STEP " .. name)
    for _ = 1, seconds * 10 do
        scripts.OnUpdate(scripts.frame, 0.1)
        local out = {}
        for _, t in ipairs(textures) do
            for c = 1, 3 do out[#out + 1] = ("%02x"):format(math.floor(t.rgb[c] * 255)) end
        end
        out = table.concat(out)
        if out ~= last then last = out; print("FRAME " .. out) end
    end
end
if arg[2] == "hidden" then
    step("hidden start", 2)
    hide = nil; step("revealed", 3)
    return
end
step("calm", 4)
hide = "numbers"; step("numbers hidden", 3)
hide = "all"; step("all hidden", 3)
hide = nil; PROFS[1][2] = 242; step("skill up", 3)
has[5] = nil; step("dropped", 3)
has = {}; step("none", 3)
