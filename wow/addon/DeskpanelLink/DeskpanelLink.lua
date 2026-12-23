-- DeskpanelLink: encodes a few character values, the professions and the sellable contents of the bags into a strip of coloured
-- blocks at the top-left of the screen, for the Deskpanel bridge to read (wow/PROTOCOL.md).
-- Display only: it reads values and draws.
local VERSION = 5
local NBLOCKS, FRAME_LEN = 118, 348
local SYNC = { { 0xD3, 0x5A, 0x1C }, { 0x2E, 0xA7, 0xE4 } }
local MAX_ITEMS = 24
local NAME_LEN = 24
local MAX_PROFS, PROF_NAME_LEN = 6, 18
local NAME_TICKS = 3 -- the name slot moves to the next item every 0.3 s
local FIGHT_TICKS = 5 -- the damage meter and the stats are read every 0.5 s
local DEFAULTS = { hidden = false, debug = false, auto = false, size = 4, ignore = {} } -- the account's
local MY_DEFAULTS = { session = 0, counts = {} } -- this character's: each has its own farming session
-- Never for sale as a raw material: containers, weapons, armour, ammunition, quivers, quest items, keys.
local SKIP_CLASS = { [1] = true, [2] = true, [4] = true, [6] = true, [11] = true, [12] = true, [13] = true }

local band, bxor, lshift, rshift = bit.band, bit.bxor, bit.lshift, bit.rshift
local floor, min, max = math.floor, math.min, math.max
local secret = issecretvalue or function() return false end

local db, my, charID -- charID: 4 bytes that tell this character from the account's others
local buf, prev, n, seq = {}, {}, 0, 0
local view = {}   -- the values behind the current frame, for /dpl debug
local items = {}  -- what's for sale in the bags: { id =, bag =, looted = }, at most MAX_ITEMS
local profs = {}  -- the character's professions: { name =, rank =, max =, bonus = }, at most MAX_PROFS
local bagsDirty, force = true, true
local nameAt, profAt, nameTick, fightTick = 1, 1, 0, 0

-- Forever hides some values from addons ("secrets"): one of those reads as the default instead.
local function num(v, default)
    if secret(v) or type(v) ~= "number" then return default end
    return v
end
local function flag(v)
    if secret(v) then return false end
    return v and true or false
end
local function str(v)
    if secret(v) or type(v) ~= "string" then return "" end
    return v
end
-- A byte as a colour channel. The quarter step keeps it exact whether the client rounds or truncates
-- (plain v / 255 came out one low for some values, e.g. 0xD0 drew as 0xCF).
local function chan(v) return (v + 0.25) / 255 end
local function say(msg) print("|cff66ccffDeskpanelLink|r " .. msg) end
local function itemName(id) return str((C_Item.GetItemInfo(id))) end

---------------------------------------------------------------------------------------------- bags
local function bagSpace() -- ordinary bags only: a quiver or profession bag isn't loot space
    local free, total = 0, 0
    for bag = 0, 4 do
        local f, family = C_Container.GetContainerNumFreeSlots(bag)
        if family == 0 then
            free = free + num(f, 0)
            total = total + num(C_Container.GetContainerNumSlots(bag), 0)
        end
    end
    return min(free, 255), min(total, 255)
end

-- Everything in the bags that could go on the auction house: not bound, not junk, not gear, not ignored.
local function scanBags()
    local count = {}
    for bag = 0, 4 do
        for slot = 1, num(C_Container.GetContainerNumSlots(bag), 0) do
            local info = C_Container.GetContainerItemInfo(bag, slot)
            local id = info and num(info.itemID, nil)
            if id and not flag(info.isBound) and num(info.quality, 1) > 0 and not db.ignore[id] then
                local classID = select(6, C_Item.GetItemInfoInstant(id))
                if not SKIP_CLASS[num(classID, -1)] then
                    count[id] = (count[id] or 0) + num(info.stackCount, 1)
                end
            end
        end
    end
    wipe(items)
    for id, c in pairs(count) do
        items[#items + 1] = { id = id, bag = min(c, 65535), looted = min(my.counts[id] or 0, 65535) }
    end
    -- ponytail: with more than 24 kinds in the bags the addon can't rank by price (it has none), so what was
    -- looted this session goes first, then the biggest piles. Price-ranked if Auctionator's in-game API is wanted.
    table.sort(items, function(a, b)
        if a.looted ~= b.looted then return a.looted > b.looted end
        if a.bag ~= b.bag then return a.bag > b.bag end
        return a.id < b.id
    end)
    for i = #items, MAX_ITEMS + 1, -1 do items[i] = nil end
    bagsDirty = false
end

local function durability() -- the most worn equipped item, percent; 255 = nothing wears
    local worst = 255
    for slot = 1, 18 do
        local cur, top = GetInventoryItemDurability(slot)
        cur, top = num(cur, nil), num(top, nil)
        if cur and top and top > 0 then worst = min(worst, floor(cur * 100 / top)) end
    end
    return worst
end

---------------------------------------------------------------------------------------------- combat
-- This fight's damage (the last fight's, once it's over) from the game's own damage meter: per second, total.
-- Forever keeps the combat log from addons, so there is no adding it up here.
local function fight()
    local M, E = C_DamageMeter, Enum
    if not (M and M.GetCombatSessionFromType and E.DamageMeterSessionType and E.DamageMeterType) then return 0, 0 end
    local ok, s = pcall(M.GetCombatSessionFromType, E.DamageMeterSessionType.Current, E.DamageMeterType.DamageDone)
    if not ok or type(s) ~= "table" or type(s.combatSources) ~= "table" then return 0, 0 end
    local me = UnitName("player")
    for _, c in ipairs(s.combatSources) do
        if flag(c.isLocalPlayer) or str(c.name) == me then
            return min(floor(num(c.amountPerSecond, 0) + 0.5), 65535), min(floor(num(c.totalAmount, 0)), 0xFFFFFFFF)
        end
    end
    return 0, 0
end

-- A stat with gear and buffs, when the client gives one. In combat Forever hides the stats (they read as secrets):
-- nil then, and the value from before the fight stays.
local function stat(base, effective)
    local v = num(effective, num(base, nil))
    return v and max(0, min(floor(v), 65535))
end

local hasAmmoSlot, AMMO_SLOT = pcall(GetInventorySlotInfo, "AmmoSlot")

local function readFight()
    local v = view
    v.ammo = v.ammo or 65535 -- 65535: no ammunition slot, or nothing in it
    if hasAmmoSlot and AMMO_SLOT then
        if num(GetInventoryItemID("player", AMMO_SLOT), nil) then
            local count = num(GetInventoryItemCount("player", AMMO_SLOT), nil)
            if count then v.ammo = min(count, 65534) end -- hidden: the last count stays
        else
            v.ammo = 65535
        end
    end
    v.dps, v.damage = fight()
    v.stats = v.stats or { 0, 0, 0, 0, 0 }
    for i = 1, 5 do v.stats[i] = stat(UnitStat("player", i)) or v.stats[i] end -- strength, agility, stamina, intellect, spirit
    local base, plus, minus = UnitAttackPower("player")
    v.ap = num(base, nil) and stat(base + num(plus, 0) + num(minus, 0)) or v.ap or 0
    local crit = num(GetCritChance(), nil)
    v.crit = crit and stat(crit * 10 + 0.5) or v.crit or 0 -- tenths of a percent
    v.armor = stat(UnitArmor("player")) or v.armor or 0
end

---------------------------------------------------------------------------------------------- professions
-- The character's professions in the game's order: the two main ones, then the secondary ones. Called with
-- pcall(GetProfessions): that leaves nil gaps for the ones the character doesn't have, so every return is looked at.
local function readProfs(ok, ...)
    if not ok then return end
    local list, was = {}, {}
    for _, p in ipairs(profs) do was[p.name] = p end
    for i = 1, select("#", ...) do
        local index = num((select(i, ...)), nil)
        if index and #list < MAX_PROFS then
            local found, name, _, rank, top, _, _, _, bonus = pcall(GetProfessionInfo, index)
            name = found and str(name) or ""
            if name ~= "" then
                local old = was[name] or {} -- a figure the client hides keeps its last readable value
                local level, cap = stat(rank) or old.rank, stat(top) or old.max
                if level and cap then -- never read yet (a login during a fight): not listed until it has been
                    list[#list + 1] = { name = name, rank = level, max = cap, bonus = stat(bonus) or old.bonus or 0 }
                end
            end
        end
    end
    -- Nothing readable during a fight is the client hiding them, not a character who dropped them all.
    if #list > 0 or not view.combat then profs = list end
end

---------------------------------------------------------------------------------------------- encoding
local function u8(v) n = n + 1; buf[n] = band(v, 0xFF) end
local function u16(v) u8(rshift(v, 8)); u8(v) end
local function u32(v) u8(rshift(v, 24)); u8(rshift(v, 16)); u8(rshift(v, 8)); u8(v) end
local function text(s, len)
    for i = 1, len do
        local b = s:byte(i) or 0
        if b ~= 0 and (b < 32 or b > 126) then b = 63 end -- '?'
        u8(b)
    end
end

local function crc8(bytes, len)
    local c = 0
    for i = 1, len do
        c = bxor(c, bytes[i])
        for _ = 1, 8 do
            if band(c, 0x80) ~= 0 then c = band(bxor(lshift(c, 1), 0x07), 0xFF) else c = band(lshift(c, 1), 0xFF) end
        end
    end
    return c
end

local function gather()
    if bagsDirty then scanBags() end
    local v = view
    v.level = min(num(UnitLevel("player"), 0), 255)
    v.xp, v.xpMax = num(UnitXP("player"), 0), num(UnitXPMax("player"), 0)
    v.rested = num(GetXPExhaustion(), 0)
    v.money = min(num(GetMoney(), 0), 0xFFFFFFFF)
    v.bagFree, v.bagTotal = bagSpace()
    v.combat, v.dead = flag(UnitAffectingCombat("player")), flag(UnitIsDeadOrGhost("player"))
    v.resting, v.mounted = flag(IsResting()), flag(IsMounted())
    v.flying = flag(UnitOnTaxi("player")) -- on a flight path, which also counts as mounted
    v.mail = flag(HasNewMail()) -- the minimap envelope: unread mail is waiting
    v.instance = flag((IsInInstance())) -- a dungeon, raid, battleground or scenario: every fight there counts
    v.durability = durability()
    v.zone, v.subzone = str(GetRealZoneText()), str(GetSubZoneText())
    fightTick = fightTick - 1
    if fightTick <= 0 then
        fightTick = FIGHT_TICKS
        readFight()
        if GetProfessions and GetProfessionInfo then readProfs(pcall(GetProfessions)) end
    end

    n = 2 -- bytes 1 and 2 (version, sequence) are set in update()
    u8(v.level); u32(v.xp); u32(v.xpMax); u32(v.rested); u32(v.money)
    u8(v.bagFree); u8(v.bagTotal)
    u8((v.combat and 1 or 0) + (v.dead and 2 or 0) + (v.resting and 4 or 0) + (v.mounted and 8 or 0) + my.session * 16)
    u8(v.durability)
    text(v.zone, 24); text(v.subzone, 24)
    -- One item's name at a time, taking turns: the bridge remembers them.
    nameTick = nameTick + 1
    if nameTick >= NAME_TICKS then nameTick = 0; nameAt = nameAt + 1; profAt = profAt + 1 end
    if nameAt > #items then nameAt = 1 end
    if profAt > #profs then profAt = 1 end
    local named = items[nameAt]
    u32(named and named.id or 0); text(named and itemName(named.id) or "", NAME_LEN)
    u8(#items)
    for i = 1, MAX_ITEMS do
        local it = items[i]
        u32(it and it.id or 0); u16(it and it.bag or 0); u16(it and it.looted or 0)
    end
    -- bit 0: /dpl auto; 1: on a flight path; 2: mail waiting; 3: in an instance
    u8((db.auto and 1 or 0) + (v.flying and 2 or 0) + (v.mail and 4 or 0) + (v.instance and 8 or 0))
    u16(v.dps); u32(v.damage)
    for i = 1, 5 do u16(v.stats[i]) end
    u16(v.ap); u16(v.crit); u16(v.armor)
    u16(v.ammo)
    u32(charID)
    -- One profession at a time, taking turns like the names: the bridge puts them together.
    local p = profs[profAt]
    u8(#profs); u8(p and profAt - 1 or 0)
    u16(p and p.rank or 0); u16(p and p.max or 0); u16(p and p.bonus or 0)
    text(p and p.name or "", PROF_NAME_LEN)
end

---------------------------------------------------------------------------------------------- drawing
-- No parent: the strip ignores the UI scale and stays up when the UI is hidden (Alt-Z).
local strip = CreateFrame("Frame")
strip:SetFrameStrata("TOOLTIP")
local blocks = {}
local debugBox, debugText

local function layout()
    local _, physH = GetPhysicalScreenSize()
    local px = 768 / physH / strip:GetEffectiveScale() -- one physical pixel, in this frame's units
    local side = px * db.size
    strip:ClearAllPoints()
    strip:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 0, 0)
    strip:SetSize(side * NBLOCKS, side)
    for i = 1, NBLOCKS do
        local t = blocks[i]
        if not t then
            t = strip:CreateTexture(nil, "OVERLAY")
            t:SetSnapToPixelGrid(false)
            t:SetTexelSnappingBias(0)
            blocks[i] = t
        end
        t:ClearAllPoints()
        t:SetPoint("TOPLEFT", strip, "TOPLEFT", (i - 1) * side, 0)
        t:SetSize(side, side)
    end
    for i = 1, 2 do blocks[i]:SetColorTexture(chan(SYNC[i][1]), chan(SYNC[i][2]), chan(SYNC[i][3]), 1) end
    strip:SetShown(not db.hidden)
    force = true
end

local function coins(c)
    return ("%dg %ds %dc"):format(floor(c / 10000), floor(c / 100) % 100, c % 100)
end

local function drawDebug()
    if not debugBox then
        debugBox = CreateFrame("Frame", nil, UIParent, "BackdropTemplate")
        debugBox:SetPoint("TOPLEFT", UIParent, "TOPLEFT", 4, -24)
        debugBox:SetFrameStrata("TOOLTIP")
        debugBox:SetBackdrop({ bgFile = "Interface\\Buttons\\WHITE8x8" })
        debugBox:SetBackdropColor(0, 0, 0, 0.8)
        debugText = debugBox:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
        debugText:SetPoint("TOPLEFT", 6, -6)
        debugText:SetJustifyH("LEFT")
    end
    debugBox:SetShown(db.debug)
    if not db.debug then return end
    local v = view
    local lines = {
        ("DeskpanelLink v%d  seq %d  crc %02X  block %d px%s"):format(VERSION, seq, buf[FRAME_LEN] or 0, db.size,
            db.hidden and "  (strip hidden)" or ""),
        ("level %d   xp %d / %d   rested %d"):format(v.level, v.xp, v.xpMax, v.rested),
        ("money %s   bags %d / %d   durability %s"):format(coins(v.money), v.bagFree, v.bagTotal,
            v.durability == 255 and "n/a" or v.durability .. "%"),
        ("combat %s  dead %s  resting %s  mounted %s  mail %s  session %d"):format(tostring(v.combat), tostring(v.dead),
            tostring(v.resting), tostring(v.mounted), tostring(v.mail), my.session),
        ("zone '%s'   subzone '%s'"):format(v.zone, v.subzone),
        ("fight %d dps, %d damage   str %d agi %d sta %d int %d spi %d   ap %d  crit %.1f%%  armor %d  ammo %d"):format(v.dps, v.damage,
            v.stats[1], v.stats[2], v.stats[3], v.stats[4], v.stats[5], v.ap, v.crit / 10, v.armor, v.ammo),
        ("%d kinds for sale in the bags (in bags / looted this session):"):format(#items),
    }
    for i = 1, min(#items, 12) do
        local it = items[i]
        lines[#lines + 1] = ("  %d  %s  x%d / +%d"):format(it.id, itemName(it.id), it.bag, it.looted)
    end
    local known = {}
    for i, p in ipairs(profs) do known[i] = ("%s %d/%d +%d"):format(p.name, p.rank, p.max, p.bonus) end
    table.insert(lines, #lines - min(#items, 12), "professions (level/cap +bonus): " .. (known[1] and table.concat(known, ", ") or "none"))
    if #items > 12 then lines[#lines + 1] = ("  ... and %d more"):format(#items - 12) end
    debugText:SetText(table.concat(lines, "\n"))
    debugBox:SetSize(debugText:GetStringWidth() + 12, debugText:GetStringHeight() + 12)
end

local function update()
    gather()
    local changed = force
    for i = 3, FRAME_LEN - 1 do
        if buf[i] ~= prev[i] then changed = true; break end
    end
    if not changed then return end
    force = false
    seq = (seq + 1) % 256
    buf[1], buf[2] = VERSION, seq
    buf[FRAME_LEN] = crc8(buf, FRAME_LEN - 1)
    for i = 1, FRAME_LEN do prev[i] = buf[i] end
    for b = 0, NBLOCKS - 3 do
        blocks[b + 3]:SetColorTexture(chan(buf[b * 3 + 1]), chan(buf[b * 3 + 2]), chan(buf[b * 3 + 3]), 1)
    end
    drawDebug()
end

---------------------------------------------------------------------------------------------- loot
-- "You receive loot: %sx%d" -> "^You receive loot: (.+)x(%d+)$", whatever the client's language.
local function pattern(fmt)
    if type(fmt) ~= "string" then return nil end
    fmt = fmt:gsub("[%(%)%.%+%-%*%?%[%]%^%$]", "%%%0")
    fmt = fmt:gsub("%%%d%$s", "(.+)"):gsub("%%%d%$d", "(%%d+)"):gsub("%%s", "(.+)"):gsub("%%d", "(%%d+)")
    return "^" .. fmt .. "$"
end
local LOOT_MANY, LOOT_ONE = pattern(LOOT_ITEM_SELF_MULTIPLE), pattern(LOOT_ITEM_SELF)

local function onLoot(msg)
    if secret(msg) or type(msg) ~= "string" then return end
    local link, qty
    if LOOT_MANY then link, qty = msg:match(LOOT_MANY) end
    if not link and LOOT_ONE then link, qty = msg:match(LOOT_ONE), 1 end
    if not link then return end
    local id = tonumber(link:match("|Hitem:(%d+)"))
    if id then
        my.counts[id] = (my.counts[id] or 0) + (tonumber(qty) or 1)
        bagsDirty = true
    end
end

---------------------------------------------------------------------------------------------- commands
local function list()
    say(("strip %s, block %d px, session %d. %d kinds for sale in the bags:"):format(db.hidden and "hidden" or "shown",
        db.size, my.session, #items))
    for _, it in ipairs(items) do
        print(("   %d  %s  x%d in bags, +%d looted"):format(it.id, itemName(it.id), it.bag, it.looted))
    end
    for id in pairs(db.ignore) do print(("   ignored: %d  %s"):format(id, itemName(id))) end
end

SLASH_DESKPANELLINK1 = "/dpl"
SlashCmdList.DESKPANELLINK = function(input)
    local cmd, arg = input:match("^(%S*)%s*(.-)%s*$")
    cmd = cmd:lower()
    local id = tonumber(arg) or tonumber(arg:match("item:(%d+)"))
    if cmd == "hide" or cmd == "show" then
        db.hidden = cmd == "hide"
        strip:SetShown(not db.hidden)
        say("strip " .. (db.hidden and "hidden: the panel will show 'WoW offline'" or "shown"))
    elseif cmd == "reset" then
        wipe(my.counts)
        my.session = (my.session + 1) % 16
        say("session reset: this character's loot counts, timer and gold earned start over")
    elseif cmd == "ignore" and id then
        db.ignore[id] = true
        say("ignoring " .. id .. " " .. itemName(id))
    elseif cmd == "unignore" and id then
        db.ignore[id] = nil
        say("no longer ignoring " .. id .. " " .. itemName(id))
    elseif cmd == "auto" or cmd == "off" then
        db.auto = cmd == "auto"
        say(db.auto and "auto: the panel stays on the WoW page while the game is running"
            or "off: the panel tours its tabs as usual")
    elseif cmd == "debug" then
        db.debug = not db.debug
    elseif cmd == "size" and id then
        db.size = max(3, min(16, floor(id)))
        layout()
        say("block size " .. db.size .. " px")
    else
        list()
        print("   /dpl auto | off | hide | show | reset | ignore <itemID or link> | unignore <itemID or link> | debug | size <3-16>")
        return
    end
    bagsDirty, force = true, true
    update()
end

---------------------------------------------------------------------------------------------- events
local elapsed = 0
local events = CreateFrame("Frame")
events:RegisterEvent("PLAYER_LOGIN")
events:SetScript("OnEvent", function(_, event, msg)
    if event == "CHAT_MSG_LOOT" then
        onLoot(msg)
    elseif event == "BAG_UPDATE_DELAYED" then
        bagsDirty = true
    elseif event == "PLAYER_LOGIN" then
        DeskpanelLinkDB = DeskpanelLinkDB or {}
        db = DeskpanelLinkDB
        for k, v in pairs(DEFAULTS) do
            if db[k] == nil then db[k] = type(v) == "table" and {} or v end
        end
        db.items = nil -- version 1's tracked list
        db.session, db.counts = nil, nil -- version 3's one session for the whole account: every character's loot in one pot
        DeskpanelLinkCharDB = DeskpanelLinkCharDB or {}
        my = DeskpanelLinkCharDB
        for k, v in pairs(MY_DEFAULTS) do
            if my[k] == nil then my[k] = type(v) == "table" and {} or v end
        end
        charID = 0 -- a hash of "Name-Realm": the bridge keeps a session per character and needs only to tell them apart
        local who = str(UnitName("player")) .. "-" .. str(GetRealmName())
        for i = 1, #who do charID = (charID * 33 + who:byte(i)) % 4294967296 end
        events:RegisterEvent("CHAT_MSG_LOOT")
        events:RegisterEvent("BAG_UPDATE_DELAYED")
        events:RegisterEvent("DISPLAY_SIZE_CHANGED")
        events:RegisterEvent("UI_SCALE_CHANGED")
        layout()
        events:SetScript("OnUpdate", function(_, dt) -- about 10 times a second
            elapsed = elapsed + dt
            if elapsed >= 0.1 then
                elapsed = 0
                update()
            end
        end)
    else
        layout()
    end
end)
