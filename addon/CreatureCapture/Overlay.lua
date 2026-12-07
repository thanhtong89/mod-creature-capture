-- Creature Capture Addon - Resonance overlay
-- Status icons under enemy nameplates (RUNITS) and a team status row under the guardian frames (RSTATE).
-- 3.3.5 nameplates carry no unit or GUID, so each plate is matched to a server unit by a GUID learned from target
-- and mouseover, else by name and health; plates that could belong to differently tagged mobs get no icons.

local CC = CreatureCapture
local R = CC.Resonance
local MAX_SLOTS = CC.MAX_SLOTS
local guardians = CC.guardians
local guardianFrames = CC.guardianFrames

-- Must match ResonanceStatus / ResonanceTeamStatus order in Resonance.h
local STATUS_ICONS = {
    [0] = "Spell_Fire_Immolation", "Spell_Frost_FrostNova", "Spell_Nature_Lightning", "Ability_Creature_Poison_06",
    "Ability_Gouge", "Spell_Shadow_ShadowWordPain", "Spell_Arcane_Arcane04", "Spell_Holy_HolySmite",
    "Ability_Warrior_Sunder", "Spell_Frost_Stun", "Spell_Nature_StrangleVines", "Ability_Druid_Typhoon",
    "Spell_Shadow_Possession", "Spell_Holy_Silence", "Ability_Warrior_Riposte", "Spell_Nature_Reincarnation",
}
local TEAM_ICONS = { [0] = "Spell_Holy_Renew", "Spell_Holy_PowerWordShield", "Spell_Nature_BloodLust" }
local TEAM_INFO = {
    [0] = "Built by heals on your team. Holy Signals react with it: Smite.",
    "Built by shields and damage reduction on your team. Absorb Signals react with it: Bulwark.",
    "Built by haste and damage buffs on your team. While it is active every Signal is 25% stronger.",
}
-- Team statuses a ready reaction uses up
local TEAM_REACTION_STATUS = { Smite = 0, Bulwark = 1 }

local ELEMENT_COUNT = 8 -- Burn .. Radiance: what Prismatic ("any element") reacts with; not Break
local ICON_SIZE = 14
local ICON_GAP = 2
local MAX_ICONS = 6
local TEAM_ICON_SIZE = 18
local HEALTH_TOLERANCE = 0.03 -- of max health; the plate's health moves between server updates
local TICK = 0.2

local function IsEnabled()
    return CreatureCaptureDB.plates ~= false
end

local function HexToRGB(hex)
    return tonumber(hex:sub(1, 2), 16) / 255, tonumber(hex:sub(3, 4), 16) / 255, tonumber(hex:sub(5, 6), 16) / 255
end

local function NormGuid(guid)
    if not guid then
        return nil
    end
    return (guid:upper():gsub("^0X", ""))
end

-- ============================================================================
-- Status icon widget
-- ============================================================================

-- Pulsing gold glows
local glows = {}
local pulse = 0

local function SetGlow(icon, on)
    if on then
        icon.glow:Show()
        glows[icon.glow] = true
    else
        icon.glow:Hide()
        glows[icon.glow] = nil
    end
end

local function CreateStatusIcon(parent, size)
    local f = CreateFrame("Frame", nil, parent)
    f:SetWidth(size)
    f:SetHeight(size)
    f.size = size

    local border = f:CreateTexture(nil, "BACKGROUND")
    border:SetPoint("TOPLEFT", f, "TOPLEFT", -1, 1)
    border:SetPoint("BOTTOMRIGHT", f, "BOTTOMRIGHT", 1, -1)
    border:SetTexture(0, 0, 0, 1)
    f.border = border

    local icon = f:CreateTexture(nil, "ARTWORK")
    icon:SetAllPoints()
    icon:SetTexCoord(0.08, 0.92, 0.08, 0.92)
    f.icon = icon

    local cd = CreateFrame("Cooldown", nil, f)
    cd:SetAllPoints()
    cd:SetReverse(true)
    cd.noCooldownCount = true -- no OmniCC numbers on icons this small
    f.cd = cd

    -- Buildup bar under a status that is still filling
    local fillBg = f:CreateTexture(nil, "BORDER")
    fillBg:SetHeight(2)
    fillBg:SetPoint("TOPLEFT", f, "BOTTOMLEFT", 0, -1)
    fillBg:SetPoint("TOPRIGHT", f, "BOTTOMRIGHT", 0, -1)
    fillBg:SetTexture(0, 0, 0, 0.8)
    f.fillBg = fillBg

    local fill = f:CreateTexture(nil, "OVERLAY")
    fill:SetHeight(2)
    fill:SetPoint("TOPLEFT", fillBg, "TOPLEFT")
    f.fill = fill

    local glow = f:CreateTexture(nil, "OVERLAY")
    glow:SetTexture("Interface\\Buttons\\UI-ActionButton-Border")
    glow:SetBlendMode("ADD")
    glow:SetVertexColor(1, 0.8, 0.1)
    glow:SetWidth(size * 2)
    glow:SetHeight(size * 2)
    glow:SetPoint("CENTER")
    glow:Hide()
    f.glow = glow

    return f
end

-- entry: { id, active, value } from R.ParseEntries (value = deciseconds left, or buildup %), or nil for inactive.
-- cdCache keeps each status's timer start so the spiral does not restart on every update.
local function UpdateIcon(f, iconName, colorHex, entry, cdCache, glowing)
    if f.iconName ~= iconName then
        f.iconName = iconName
        if not f.icon:SetTexture("Interface\\Icons\\" .. iconName) then
            f.icon:SetTexture(HexToRGB(colorHex))
        end
    end

    local r, g, b = HexToRGB(colorHex)
    f.border:SetTexture(r, g, b, 1)

    if entry and entry.active then
        f.icon:SetDesaturated(false)
        f.icon:SetVertexColor(1, 1, 1)
        f:SetAlpha(1)

        local now = GetTime()
        local expires = now + entry.value / 10
        local timer = cdCache.old[entry.id]
        if not timer or math.abs(timer.start + timer.duration - expires) > 0.6 then
            timer = { start = now, duration = entry.value / 10 }
        end
        cdCache.new[entry.id] = timer
        if f.cdStart ~= timer.start then
            f.cdStart = timer.start
            f.cd:SetCooldown(timer.start, timer.duration)
        end
        f.cd:Show()
        f.fillBg:Hide()
        f.fill:Hide()
    else
        if not f.icon:SetDesaturated(true) then
            f.icon:SetVertexColor(0.6, 0.6, 0.6)
        end
        f.cdStart = nil
        f.cd:Hide()

        if entry then
            f:SetAlpha(0.7)
            f.fill:SetWidth(math.max(1, f.size * math.min(entry.value, 100) / 100))
            f.fill:SetTexture(r, g, b, 1)
            f.fillBg:Show()
            f.fill:Show()
        else
            f:SetAlpha(0.3)
            f.fillBg:Hide()
            f.fill:Hide()
        end
    end

    SetGlow(f, glowing)
end

local function NewCdCache(old)
    return { old = old and old.new or {}, new = {} }
end

-- ============================================================================
-- Units from the server
-- ============================================================================

-- { guid, hp, maxHp, readySlot, readyStatus, readyAnyElement, statuses, key, name, plate }
local units = {}
local pendingSeq, pendingParts

local function ParseUnit(entry)
    -- <guid hex>/<health>/<max health>/<ready>/<statuses>/<name>
    local guid, hp, maxHp, ready, statuses, name = strsplit("/", entry, 6)
    if not name then
        return nil
    end

    local u = {
        guid = NormGuid(guid),
        hp = tonumber(hp) or 0,
        maxHp = tonumber(maxHp) or 0,
        readySlot = -1,
        statuses = R.ParseEntries(statuses),
        key = ready .. "/" .. statuses,
        name = name,
    }

    -- "<slot>.<status id>", "<slot>.e" (any element), "<slot>.t<team id>", "<slot>.c" (chain) or "-"
    local slot, code = ready:match("^(%d+)%.(.+)$")
    if slot then
        u.readySlot = tonumber(slot)
        u.readyStatus = tonumber(code)
        u.readyAnyElement = code == "e"
    end
    return u
end

-- ============================================================================
-- Nameplates
-- ============================================================================

local plates = {}   -- nameplate frame -> plate record
local plateList = {}
local checked = {}  -- WorldFrame children already looked at
local lastChildCount = 0

local function TexturePathHas(region, pattern)
    if region:GetObjectType() ~= "Texture" then
        return false
    end
    local path = region:GetTexture()
    return path and path:lower():find(pattern) ~= nil
end

local function IsNameplate(frame)
    if frame:GetName() then
        return false
    end
    for _, region in ipairs({ frame:GetRegions() }) do
        if TexturePathHas(region, "nameplate%-border") then
            return true
        end
    end
    return false
end

local function HideOverlay(rec)
    if rec.overlay then
        for _, icon in ipairs(rec.overlay.icons) do
            SetGlow(icon, false)
        end
        rec.overlay:Hide()
        rec.overlay.cdCache = nil
    end
end

local function SetupPlate(frame)
    local rec = { frame = frame }
    for _, region in ipairs({ frame:GetRegions() }) do
        if region:GetObjectType() == "FontString" then
            rec.name = rec.name or region
        elseif TexturePathHas(region, "nameplate%-glow") then
            rec.highlight = region
        end
    end
    for _, child in ipairs({ frame:GetChildren() }) do
        if child:GetObjectType() == "StatusBar" then
            if not rec.health then
                rec.health = child
            elseif not rec.cast then
                rec.cast = child
            end
        end
    end

    -- Plates are recycled: forget who this one was
    frame:HookScript("OnHide", function()
        rec.guid = nil
        rec.unit = nil
        HideOverlay(rec)
    end)
    return rec
end

local function ScanPlates()
    local count = WorldFrame:GetNumChildren()
    if count == lastChildCount then
        return
    end
    lastChildCount = count

    for _, frame in ipairs({ WorldFrame:GetChildren() }) do
        if not checked[frame] then
            checked[frame] = true
            if IsNameplate(frame) then
                local rec = SetupPlate(frame)
                plates[frame] = rec
                table.insert(plateList, rec)
            end
        end
    end
end

local function PlateName(rec)
    return rec.name and rec.name:GetText()
end

local function PlateHealth(rec)
    if not rec.health then
        return nil, nil
    end
    local _, maxHp = rec.health:GetMinMaxValues()
    return rec.health:GetValue(), maxHp
end

local function HealthClose(rec, hp, maxHp)
    local cur, max = PlateHealth(rec)
    if not cur then
        return false
    end
    local tolerance = math.max(1, maxHp * HEALTH_TOLERANCE)
    return math.abs(max - maxHp) <= tolerance and math.abs(cur - hp) <= tolerance
end

-- Gives the plate showing unitId that unit's GUID, when exactly one shown plate fits.
local function LearnPlate(unitId, fits)
    if not UnitExists(unitId) or UnitIsFriend("player", unitId) then
        return
    end

    local guid = NormGuid(UnitGUID(unitId))
    local name = UnitName(unitId)
    local hp, maxHp = UnitHealth(unitId), UnitHealthMax(unitId)
    local found
    for _, rec in ipairs(plateList) do
        if rec.frame:IsVisible() and fits(rec) and PlateName(rec) == name and HealthClose(rec, hp, maxHp) then
            if found then
                return
            end
            found = rec
        end
    end

    if found then
        for _, rec in ipairs(plateList) do
            if rec.guid == guid then
                rec.guid = nil
            end
        end
        found.guid = guid
    end
end

-- Without C_NamePlate the target's plate is the one left at full alpha; the mouseover's shows its highlight.
local function IsTargetPlate(rec)
    return rec.frame:GetAlpha() > 0.99
end

local function IsMouseoverPlate(rec)
    return rec.highlight and rec.highlight:IsShown()
end

local function MatchPlates()
    local byGuid = {}
    for _, u in ipairs(units) do
        u.plate = nil
        byGuid[u.guid] = u
    end

    for _, rec in ipairs(plateList) do
        rec.unit = nil
        if rec.guid and rec.frame:IsVisible() and byGuid[rec.guid] then
            rec.unit = byGuid[rec.guid]
            rec.unit.plate = rec
        end
    end

    for _, u in ipairs(units) do
        if not u.plate then
            local candidates = {}
            for _, rec in ipairs(plateList) do
                if rec.frame:IsVisible() and not rec.unit and not rec.guid and PlateName(rec) == u.name
                    and HealthClose(rec, u.hp, u.maxHp) then
                    table.insert(candidates, rec)
                end
            end

            if #candidates == 1 then
                candidates[1].unit = u
                candidates[1].guid = u.guid
                u.plate = candidates[1]
            elseif #candidates > 1 then
                -- Look-alike mobs: only fine if every unit they could be shows the same thing
                local twins = {}
                local same = true
                local first = candidates[1]
                for _, other in ipairs(units) do
                    if not other.plate and other.name == u.name and HealthClose(first, other.hp, other.maxHp) then
                        table.insert(twins, other)
                        same = same and other.key == u.key
                    end
                end
                if same then
                    for i, rec in ipairs(candidates) do
                        local twin = twins[i]
                        if twin then
                            rec.unit = twin
                            twin.plate = rec
                        end
                    end
                end
            end
        end
    end
end

-- ============================================================================
-- Plate overlay
-- ============================================================================

local function CreateOverlay(rec)
    local o = CreateFrame("Frame", nil, rec.frame)
    o:SetHeight(ICON_SIZE)
    o:SetWidth(ICON_SIZE)
    -- Under the health bar, leaving room for the cast bar
    if rec.health then
        o:SetPoint("TOP", rec.health, "BOTTOM", 0, -14)
    else
        o:SetPoint("TOP", rec.frame, "BOTTOM", 0, -2)
    end
    o:SetFrameLevel(rec.frame:GetFrameLevel() + 5)

    o.icons = {}
    for i = 1, MAX_ICONS do
        local icon = CreateStatusIcon(o, ICON_SIZE)
        icon:SetPoint("LEFT", o, "LEFT", (i - 1) * (ICON_SIZE + ICON_GAP), 0)
        o.icons[i] = icon
    end

    local star = o:CreateTexture(nil, "OVERLAY")
    star:SetTexture("Interface\\TargetingFrame\\UI-RaidTargetingIcon_1")
    star:SetWidth(ICON_SIZE)
    star:SetHeight(ICON_SIZE)
    star:SetPoint("RIGHT", o, "LEFT", -3, 0)
    star:Hide()
    o.star = star

    rec.overlay = o
    return o
end

local function SortedStatuses(statuses)
    local list = {}
    for _, e in ipairs(statuses) do
        table.insert(list, e)
    end
    table.sort(list, function(a, b)
        if a.active ~= b.active then
            return a.active
        end
        return a.id < b.id
    end)
    return list
end

local function RenderPlate(rec)
    local u = rec.unit
    if not u or not IsEnabled() then
        HideOverlay(rec)
        return
    end

    local o = rec.overlay or CreateOverlay(rec)
    local list = SortedStatuses(u.statuses)
    local shown = math.min(#list, MAX_ICONS)
    local cdCache = NewCdCache(o.cdCache)

    for i, icon in ipairs(o.icons) do
        local e = list[i]
        if i <= shown and STATUS_ICONS[e.id] then
            local glowing = u.readySlot >= 0 and e.active
                and (u.readyStatus == e.id or (u.readyAnyElement and e.id < ELEMENT_COUNT))
            UpdateIcon(icon, STATUS_ICONS[e.id], R.STATUS_COLORS[e.id], e, cdCache, glowing)
            icon:Show()
        else
            SetGlow(icon, false)
            icon:Hide()
        end
    end
    o.cdCache = cdCache

    o:SetWidth(math.max(1, shown * (ICON_SIZE + ICON_GAP) - ICON_GAP))
    if u.readySlot >= 0 then
        o.star:Show()
    else
        o.star:Hide()
    end
    o:Show()
end

local function RenderPlates()
    for _, rec in ipairs(plateList) do
        RenderPlate(rec)
    end
end

-- Reaction text over the plate of the unit a Signal hit
local POPUP_HOLD = 1.2
local POPUP_FADE = 0.8

local function ShowPlatePopup(rec, text)
    local p = rec.popup
    if not p then
        p = CreateFrame("Frame", nil, rec.frame)
        p:SetWidth(200)
        p:SetHeight(20)
        p:SetPoint("BOTTOM", rec.frame, "TOP", 0, 4)
        p:SetFrameLevel(rec.frame:GetFrameLevel() + 6)
        p.text = p:CreateFontString(nil, "OVERLAY", "GameFontNormalLarge")
        p.text:SetPoint("CENTER")
        p:SetScript("OnUpdate", function(self, elapsed)
            self.elapsed = self.elapsed + elapsed
            if self.elapsed > POPUP_HOLD + POPUP_FADE then
                self:Hide()
            elseif self.elapsed > POPUP_HOLD then
                self:SetAlpha(1 - (self.elapsed - POPUP_HOLD) / POPUP_FADE)
            end
        end)
        rec.popup = p
    end

    p.text:SetText(text)
    p.elapsed = 0
    p:SetAlpha(1)
    p:Show()
end

-- Called by Resonance.lua on SIGNAL; returns true when the reaction was shown over a plate.
function CC.OnResonanceSignal(slot, reaction, multiplier, chain)
    if not IsEnabled() then
        return false
    end

    local targetGuid = NormGuid(UnitGUID("target"))
    local best
    for _, u in ipairs(units) do
        if u.plate and u.readySlot == slot and (not best or u.guid == targetGuid) then
            best = u
        end
    end
    if not best then
        return false
    end

    ShowPlatePopup(best.plate,
        string.format("%s!  |cffffffffx%s|r  |cff66ccffChain %d|r", reaction, multiplier, chain))
    return true
end

-- ============================================================================
-- RUNITS
-- ============================================================================

-- RUNITS:<seq>:<part>:<parts>:<entry>;<entry>...
function CC.OnResonanceUnits(msg)
    local _, seq, part, parts, body = strsplit(":", msg, 5)
    seq, part, parts = tonumber(seq), tonumber(part), tonumber(parts)
    if not (seq and part and parts) then
        return
    end

    if pendingSeq ~= seq then
        pendingSeq = seq
        pendingParts = {}
    end
    pendingParts[part] = body or ""
    for i = 1, parts do
        if not pendingParts[i] then
            return
        end
    end

    local list = {}
    for i = 1, parts do
        for entry in string.gmatch(pendingParts[i], "[^;]+") do
            local u = ParseUnit(entry)
            if u then
                table.insert(list, u)
            end
        end
    end
    units = list
    pendingParts = {}

    MatchPlates()
    RenderPlates()
end

-- ============================================================================
-- Team status row under the guardian frames
-- ============================================================================

local teamRow = CreateFrame("Frame", "CaptureResonanceTeamRow", UIParent)
teamRow:SetWidth(3 * (TEAM_ICON_SIZE + 4) - 4)
teamRow:SetHeight(TEAM_ICON_SIZE)
teamRow:Hide()

local teamIcons = {}
local teamCdCache = NewCdCache(nil)
local teamEntries = {}

for i = 0, 2 do
    local icon = CreateStatusIcon(teamRow, TEAM_ICON_SIZE)
    icon:SetPoint("RIGHT", teamRow, "RIGHT", -(2 - i) * (TEAM_ICON_SIZE + 4), 0)
    icon:EnableMouse(true)
    icon:SetScript("OnEnter", function(self)
        GameTooltip:SetOwner(self, "ANCHOR_LEFT")
        GameTooltip:AddLine(R.TEAM_STATUS_NAMES[i], HexToRGB(R.TEAM_STATUS_COLORS[i]))
        local e = teamEntries[i]
        if e and e.active then
            GameTooltip:AddLine(string.format("Active, %.1fs left", e.value / 10), 1, 1, 1)
        elseif e then
            GameTooltip:AddLine(string.format("Building, %d%%", e.value), 0.7, 0.7, 0.7)
        else
            GameTooltip:AddLine("Inactive", 0.5, 0.5, 0.5)
        end
        GameTooltip:AddLine(TEAM_INFO[i], 0.8, 0.8, 0.8, true)
        GameTooltip:Show()
    end)
    icon:SetScript("OnLeave", function() GameTooltip:Hide() end)
    teamIcons[i] = icon
end

local function LowestGuardianFrame()
    for i = MAX_SLOTS - 1, 0, -1 do
        if guardianFrames[i]:IsShown() then
            return guardianFrames[i]
        end
    end
    return nil
end

local function RefreshTeamRow()
    local state = R.state
    local anchor = LowestGuardianFrame()
    if not anchor then
        for i = 0, 2 do
            SetGlow(teamIcons[i], false)
        end
        teamRow:Hide()
        return
    end

    teamRow:ClearAllPoints()
    teamRow:SetPoint("TOPRIGHT", anchor, "BOTTOMRIGHT", 0, -4)

    teamEntries = {}
    for _, e in ipairs(state.team) do
        teamEntries[e.id] = e
    end

    -- Team statuses some ready Signal would use up
    local readyTeam = {}
    for _, reaction in pairs(state.ready) do
        local id = TEAM_REACTION_STATUS[reaction]
        if id then
            readyTeam[id] = true
        end
    end

    local cdCache = NewCdCache(teamCdCache)
    for i = 0, 2 do
        local e = teamEntries[i]
        UpdateIcon(teamIcons[i], TEAM_ICONS[i], R.TEAM_STATUS_COLORS[i], e, cdCache,
            readyTeam[i] and e ~= nil and e.active)
    end
    teamCdCache = cdCache
    teamRow:Show()
end

for i = 0, MAX_SLOTS - 1 do
    guardianFrames[i]:HookScript("OnShow", RefreshTeamRow)
    guardianFrames[i]:HookScript("OnHide", RefreshTeamRow)
end

-- Called by Resonance.lua after RSTATE and SIGREADY
function CC.OnResonanceState()
    RefreshTeamRow()
end

-- ============================================================================
-- Driver, settings
-- ============================================================================

local hintShown = false
local unseenFor = 0

local driver = CreateFrame("Frame")
local sinceTick = 0
driver:SetScript("OnUpdate", function(self, elapsed)
    pulse = pulse + elapsed
    local alpha = 0.55 + 0.45 * math.sin(pulse * 5)
    for glow in pairs(glows) do
        glow:SetAlpha(alpha)
    end

    sinceTick = sinceTick + elapsed
    if sinceTick < TICK then
        return
    end

    if #units == 0 then
        unseenFor = 0
        sinceTick = 0
        return
    end

    ScanPlates()
    LearnPlate("target", IsTargetPlate)
    LearnPlate("mouseover", IsMouseoverPlate)
    MatchPlates()
    RenderPlates()

    -- Tagged enemies but no plate on screen at all: enemy nameplates are probably off
    if IsEnabled() and not hintShown then
        local anyShown = false
        for _, rec in ipairs(plateList) do
            if rec.frame:IsVisible() then
                anyShown = true
                break
            end
        end
        unseenFor = anyShown and 0 or unseenFor + sinceTick
        if unseenFor > 5 then
            hintShown = true
            DEFAULT_CHAT_FRAME:AddMessage("|cff66ccff[Resonance]|r Turn on enemy nameplates (V) to see resonance "
                .. "statuses under enemies. |cff808080/guardian plates off hides this.|r")
        end
    end
    sinceTick = 0
end)

-- /guardian plates [on|off]
function CC.HandleSlash(msg)
    local cmd, arg = msg:match("^(%S+)%s*(%S*)$")
    if cmd ~= "plates" then
        return false
    end

    if arg == "on" then
        CreatureCaptureDB.plates = true
    elseif arg == "off" then
        CreatureCaptureDB.plates = false
    else
        CreatureCaptureDB.plates = not IsEnabled()
    end

    RenderPlates()
    DEFAULT_CHAT_FRAME:AddMessage("|cff66ccff[Resonance]|r Nameplate status icons "
        .. (IsEnabled() and "on" or "off") .. ".")
    return true
end
