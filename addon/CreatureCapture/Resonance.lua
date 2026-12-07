-- Creature Capture Addon - Resonance UI
-- Signal button (bindable), Signal-ready glow on guardian frames, chain counter, reaction pop-up, status readout
-- for the Signal target, and the team chain readout (guardian tooltips and /guardian chain).
-- Server messages: RSLOT (per guardian Signal and statuses), RSTATE (status snapshot), SIGREADY, SIGNAL.
-- RUNITS (per-enemy statuses) is passed on to Overlay.lua.

local CC = CreatureCapture
local MAX_SLOTS = CC.MAX_SLOTS
local guardians = CC.guardians
local guardianFrames = CC.guardianFrames

-- Must match ResonanceStatus / ResonanceTeamStatus order in Resonance.h
local STATUS_NAMES = {
    [0] = "Burn", "Chill", "Shock", "Poison", "Bleed", "Blight", "Flux", "Radiance", "Break",
    "Stagger", "Pinned", "Airborne", "Terror", "Muted", "Exposed", "Distracted",
}
local STATUS_COUNT = 16
local ELEMENT_MASK = 0xFF -- Burn .. Radiance: what Prismatic reacts with (not Break)

local TEAM_STATUS_NAMES = { [0] = "Recovery", "Ward", "Fervor" }
local TEAM_STATUS_COUNT = 3

local STATUS_COLORS = {
    [0] = "ff6020", "80c0ff", "c080ff", "60d040", "d03030", "a060a0", "ff80ff", "ffe080", "c0a070",
    "ffd000", "60a040", "a0d0ff", "8040a0", "a0a0a0", "ff8060", "ffffff",
}
local TEAM_STATUS_COLORS = { [0] = "40ff80", "80d0ff", "ffb040" }

local FLAG_ANY_ELEMENT = 1
local FLAG_CHAIN = 2

-- Per slot: Signal spell and status masks from RSLOT
local slotInfo = {}
-- Latest RSTATE snapshot
-- ready: guardian slot -> reaction, for every guardian whose Signal can fire now
local state = {
    chain = 0, chainDs = 0, readySlot = -1, readyReaction = "", ready = {}, team = {}, target = {}, targetName = "",
}

local function HasBit(mask, bit_index)
    return bit.band(mask, bit.lshift(1, bit_index)) ~= 0
end

local function MaskNames(mask, names, count)
    local out = {}
    for i = 0, count - 1 do
        if HasBit(mask, i) then
            table.insert(out, names[i])
        end
    end
    return out
end

local function Colored(name, color)
    return "|cff" .. color .. name .. "|r"
end

local function IsSummoned(slot)
    local g = guardians[slot]
    return g and g.creatureGuid ~= nil
end

-- Summoned guardians with a Signal, in slot order
local function SignalSlots()
    local slots = {}
    for i = 0, MAX_SLOTS - 1 do
        local info = slotInfo[i]
        if info and info.signalSpell ~= 0 and IsSummoned(i) then
            table.insert(slots, i)
        end
    end
    return slots
end

-- ============================================================================
-- Team chain readout
-- ============================================================================

local function TriggerText(info)
    local parts = {}
    for _, name in ipairs(MaskNames(info.triggers, STATUS_NAMES, STATUS_COUNT)) do
        table.insert(parts, name)
    end
    for _, name in ipairs(MaskNames(info.teamTriggers, TEAM_STATUS_NAMES, TEAM_STATUS_COUNT)) do
        table.insert(parts, name .. " (team)")
    end
    if bit.band(info.flags, FLAG_ANY_ELEMENT) ~= 0 then
        table.insert(parts, "any element")
    end
    if bit.band(info.flags, FLAG_CHAIN) ~= 0 then
        table.insert(parts, "a chain of 2+")
    end
    return #parts > 0 and table.concat(parts, ", ") or "nothing"
end

local function StatusText(mask, teamMask)
    local parts = MaskNames(mask, STATUS_NAMES, STATUS_COUNT)
    for _, name in ipairs(MaskNames(teamMask, TEAM_STATUS_NAMES, TEAM_STATUS_COUNT)) do
        table.insert(parts, name .. " (team)")
    end
    return #parts > 0 and table.concat(parts, ", ") or "nothing"
end

-- How well guardian a sets up guardian b's Signal: "Complete" when a's Signal leaves what b reacts with,
-- "Partial" when only a's spells build it, otherwise "Broken".
local function LinkVerdict(a, b)
    if bit.band(b.flags, FLAG_CHAIN) ~= 0 then
        return "Complete"
    end

    local anyElement = bit.band(b.flags, FLAG_ANY_ELEMENT) ~= 0
    if bit.band(a.leaves, b.triggers) ~= 0 or bit.band(a.teamLeaves, b.teamTriggers) ~= 0
        or (anyElement and bit.band(a.leaves, ELEMENT_MASK) ~= 0) then
        return "Complete"
    end

    if bit.band(a.applies, b.triggers) ~= 0 or bit.band(a.teamApplies, b.teamTriggers) ~= 0
        or (anyElement and bit.band(a.applies, ELEMENT_MASK) ~= 0) then
        return "Partial"
    end

    return "Broken"
end

local VERDICT_COLORS = { Complete = "40ff40", Partial = "ffd040", Broken = "ff4040" }

local function GuardianName(slot)
    local name = guardians[slot].guardianName
    return name ~= "" and name or ("Guardian " .. (slot + 1))
end

-- Lines describing a guardian's place in the chain: { text, r, g, b }
local function ChainLines(slot)
    local info = slotInfo[slot]
    if not info then
        return {}
    end

    local lines = {}
    table.insert(lines, { "Applies: " .. StatusText(info.applies, info.teamApplies), 0.8, 0.8, 0.8 })
    if info.signalSpell == 0 then
        table.insert(lines, { "No Signal (.capture signal <1-8>)", 0.5, 0.5, 0.5 })
        return lines
    end

    local spellName = GetSpellInfo(info.signalSpell) or ("spell " .. info.signalSpell)
    table.insert(lines, { "Signal: " .. spellName, 1, 0.82, 0 })
    table.insert(lines, { "Reacts with: " .. TriggerText(info), 0.8, 0.8, 0.8 })
    table.insert(lines, { "Leaves: " .. StatusText(info.leaves, info.teamLeaves), 0.8, 0.8, 0.8 })

    -- The next guardian with a Signal, wrapping around
    local slots = SignalSlots()
    if #slots >= 2 then
        for index, s in ipairs(slots) do
            if s == slot then
                local nextSlot = slots[index % #slots + 1]
                local verdict = LinkVerdict(info, slotInfo[nextSlot])
                table.insert(lines, { "Sets up " .. GuardianName(nextSlot) .. ": "
                    .. Colored(verdict, VERDICT_COLORS[verdict]), 1, 1, 1 })
                break
            end
        end
    end

    return lines
end

function CC.PrintChainReadout()
    local any = false
    for i = 0, MAX_SLOTS - 1 do
        if slotInfo[i] and IsSummoned(i) then
            any = true
            DEFAULT_CHAT_FRAME:AddMessage("|cff66ccff[Resonance]|r " .. GuardianName(i))
            for _, line in ipairs(ChainLines(i)) do
                DEFAULT_CHAT_FRAME:AddMessage("    " .. line[1], line[2], line[3], line[4])
            end
        end
    end

    if not any then
        DEFAULT_CHAT_FRAME:AddMessage("|cff66ccff[Resonance]|r No guardians summoned.")
    end
end

-- Chain info at the bottom of the guardian frame tooltip
for i = 0, MAX_SLOTS - 1 do
    guardianFrames[i]:HookScript("OnEnter", function(self)
        if not IsSummoned(self.slotIndex) or not slotInfo[self.slotIndex] then
            return
        end

        GameTooltip:AddLine(" ")
        GameTooltip:AddLine("Resonance", 0.4, 0.8, 1)
        for _, line in ipairs(ChainLines(self.slotIndex)) do
            GameTooltip:AddLine(line[1], line[2], line[3], line[4], true)
        end
        GameTooltip:Show()
    end)
end

-- ============================================================================
-- Signal-ready glow on guardian frames
-- ============================================================================

for i = 0, MAX_SLOTS - 1 do
    local f = guardianFrames[i]
    local glow = f:CreateTexture(nil, "OVERLAY")
    glow:SetTexture("Interface\\Buttons\\UI-ActionButton-Border")
    glow:SetBlendMode("ADD")
    glow:SetPoint("TOPLEFT", f, "TOPLEFT", -12, 12)
    glow:SetPoint("BOTTOMRIGHT", f, "BOTTOMRIGHT", 12, -12)
    glow:SetVertexColor(1, 0.8, 0.1, 1)
    glow:Hide()
    f.signalGlow = glow
end

-- ============================================================================
-- Per-guardian Signal button beside each guardian frame
-- ============================================================================

local guardianSignalButtons = {}

-- Bound to keys in Key Bindings > Creature Capture (Bindings.xml), and to the buttons beside the guardian frames
function CreatureCapture_FireGuardianSignal(slot)
    SendChatMessage(".capture fire " .. slot, "SAY")
end

for i = 0, MAX_SLOTS - 1 do
    local f = guardianFrames[i]
    local b = CreateFrame("Button", "CaptureGuardianSignalButton" .. i, f)
    b:SetWidth(30)
    b:SetHeight(30)
    b:SetPoint("RIGHT", f, "LEFT", -6, 0)
    b:RegisterForClicks("LeftButtonUp")

    local icon = b:CreateTexture(nil, "ARTWORK")
    icon:SetAllPoints()
    icon:SetTexCoord(0.08, 0.92, 0.08, 0.92)
    b.icon = icon

    local border = b:CreateTexture(nil, "OVERLAY")
    border:SetTexture("Interface\\Buttons\\UI-ActionButton-Border")
    border:SetBlendMode("ADD")
    border:SetWidth(54)
    border:SetHeight(54)
    border:SetPoint("CENTER")
    border:SetVertexColor(1, 0.8, 0.1)
    border:Hide()
    b.glow = border

    local label = b:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
    label:SetPoint("RIGHT", b, "LEFT", -4, 0)
    label:SetJustifyH("RIGHT")
    b.label = label

    b:SetScript("OnClick", function()
        CreatureCapture_FireGuardianSignal(i + 1)
    end)
    b:SetScript("OnEnter", function(self)
        local info = slotInfo[i]
        local g = guardians[i]
        GameTooltip:SetOwner(self, "ANCHOR_LEFT")
        GameTooltip:AddLine((g.guardianName ~= "" and g.guardianName or "Guardian") .. " - Signal", 1, 0.82, 0)
        local spellName = info and GetSpellInfo(info.signalSpell)
        if spellName then
            GameTooltip:AddLine(spellName, 1, 1, 1)
        end
        if state.ready[i] then
            GameTooltip:AddLine("Ready: " .. state.ready[i] .. ". Click to fire.", 0.4, 1, 0.4)
        else
            GameTooltip:AddLine("Not ready against your target.", 0.6, 0.6, 0.6)
        end
        if info then
            GameTooltip:AddLine("Reacts with: " .. TriggerText(info), 0.8, 0.8, 0.8, true)
        end
        GameTooltip:AddLine("Bind a key: Key Bindings > Creature Capture.", 0.5, 0.5, 0.5, true)
        GameTooltip:Show()
    end)
    b:SetScript("OnLeave", function() GameTooltip:Hide() end)
    b:Hide()
    guardianSignalButtons[i] = b
end

local function RefreshGuardianSignalButtons()
    for i = 0, MAX_SLOTS - 1 do
        local b = guardianSignalButtons[i]
        local info = slotInfo[i]
        local spellIcon = info and info.signalSpell ~= 0 and select(3, GetSpellInfo(info.signalSpell))
        if spellIcon and IsSummoned(i) then
            b.icon:SetTexture(spellIcon)
            local reaction = state.ready[i]
            if reaction then
                b.icon:SetDesaturated(false)
                b.icon:SetVertexColor(1, 1, 1)
                b:SetAlpha(1)
                b.glow:Show()
                b.label:SetText(reaction)
            else
                if not b.icon:SetDesaturated(true) then
                    b.icon:SetVertexColor(0.5, 0.5, 0.5)
                end
                b:SetAlpha(0.6)
                b.glow:Hide()
                b.label:SetText("")
            end
            b:Show()
        else
            b:Hide()
        end
    end
end

local function RefreshGlows()
    for i = 0, MAX_SLOTS - 1 do
        if state.ready[i] and IsSummoned(i) then
            guardianFrames[i].signalGlow:Show()
        else
            guardianFrames[i].signalGlow:Hide()
        end
    end
    RefreshGuardianSignalButtons()
end

-- ============================================================================
-- Signal panel: button, chain counter, status readout
-- ============================================================================

local panel = CreateFrame("Frame", "CaptureResonancePanel", UIParent)
panel:SetWidth(220)
panel:SetHeight(74)
panel:SetPoint("BOTTOM", UIParent, "BOTTOM", 0, 290)
panel:SetBackdrop({
    bgFile = "Interface\\Tooltips\\UI-Tooltip-Background",
    edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
    tile = true, tileSize = 16, edgeSize = 12,
    insets = { left = 2, right = 2, top = 2, bottom = 2 },
})
panel:SetBackdropColor(0.05, 0.05, 0.08, 0.8)
panel:SetBackdropBorderColor(0.4, 0.8, 1, 0.8)
panel:SetMovable(true)
panel:EnableMouse(true)
panel:RegisterForDrag("LeftButton")
panel:SetScript("OnDragStart", function(self) self:StartMoving() end)
panel:SetScript("OnDragStop", function(self)
    self:StopMovingOrSizing()
    local point, _, relPoint, x, y = self:GetPoint()
    CreatureCaptureDB.resonancePanel = { point, relPoint, x, y }
end)
panel:Hide()

local signalButton = CreateFrame("Button", "CaptureSignalButton", panel)
signalButton:SetWidth(64)
signalButton:SetHeight(64)
signalButton:SetPoint("LEFT", panel, "LEFT", 5, 0)
signalButton:SetBackdrop({
    bgFile = "Interface\\Tooltips\\UI-Tooltip-Background",
    edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
    tile = true, tileSize = 16, edgeSize = 12,
    insets = { left = 2, right = 2, top = 2, bottom = 2 },
})
signalButton:SetBackdropColor(0.1, 0.1, 0.15, 1)
signalButton:RegisterForClicks("LeftButtonUp")

local signalLabel = signalButton:CreateFontString(nil, "OVERLAY", "GameFontNormal")
signalLabel:SetPoint("TOP", signalButton, "TOP", 0, -14)
signalLabel:SetText("Signal")

local signalReaction = signalButton:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
signalReaction:SetPoint("TOP", signalLabel, "BOTTOM", 0, -4)
signalReaction:SetWidth(60)
signalReaction:SetText("")

local signalGlow = signalButton:CreateTexture(nil, "OVERLAY")
signalGlow:SetTexture("Interface\\Buttons\\UI-ActionButton-Border")
signalGlow:SetBlendMode("ADD")
signalGlow:SetPoint("TOPLEFT", signalButton, "TOPLEFT", -14, 14)
signalGlow:SetPoint("BOTTOMRIGHT", signalButton, "BOTTOMRIGHT", 14, -14)
signalGlow:SetVertexColor(1, 0.8, 0.1, 1)
signalGlow:Hide()

local chainText = panel:CreateFontString(nil, "OVERLAY", "GameFontNormal")
chainText:SetPoint("TOPLEFT", signalButton, "TOPRIGHT", 6, -2)
chainText:SetPoint("RIGHT", panel, "RIGHT", -6, 0)
chainText:SetJustifyH("LEFT")

local targetText = panel:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
targetText:SetPoint("TOPLEFT", chainText, "BOTTOMLEFT", 0, -3)
targetText:SetPoint("RIGHT", panel, "RIGHT", -6, 0)
targetText:SetJustifyH("LEFT")

local teamText = panel:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
teamText:SetPoint("TOPLEFT", targetText, "BOTTOMLEFT", 0, -3)
teamText:SetPoint("RIGHT", panel, "RIGHT", -6, 0)
teamText:SetJustifyH("LEFT")

-- Bound to a key in Key Bindings > Creature Capture (Bindings.xml), and to the Signal button
function CreatureCapture_FireSignal()
    SendChatMessage(".capture signal", "SAY")
end

signalButton:SetScript("OnClick", CreatureCapture_FireSignal)
signalButton:SetScript("OnEnter", function(self)
    GameTooltip:SetOwner(self, "ANCHOR_TOP")
    GameTooltip:AddLine("Signal", 1, 0.82, 0)
    GameTooltip:AddLine("Fires the Signal that is ready against your target.", 1, 1, 1, true)
    GameTooltip:AddLine("Bind a key in Key Bindings > Creature Capture.", 0.6, 0.6, 0.6, true)
    GameTooltip:Show()
end)
signalButton:SetScript("OnLeave", function() GameTooltip:Hide() end)

-- "Burn 6.2s, Chill 60%" from the RSTATE entries
local function FormatEntries(entries, names, colors)
    local parts = {}
    for _, e in ipairs(entries) do
        local name = names[e.id]
        if name then
            if e.active then
                table.insert(parts, Colored(string.format("%s %.1fs", name, e.value / 10), colors[e.id]))
            else
                table.insert(parts, string.format("|cff808080%s %d%%|r", name, e.value))
            end
        end
    end
    return table.concat(parts, ", ")
end

local function RefreshPanel()
    if #SignalSlots() == 0 then
        panel:Hide()
        return
    end

    panel:Show()

    if state.readySlot >= 0 then
        signalReaction:SetText(state.readyReaction)
        signalLabel:SetTextColor(1, 0.82, 0)
        signalGlow:Show()
    else
        signalReaction:SetText("")
        signalLabel:SetTextColor(0.5, 0.5, 0.5)
        signalGlow:Hide()
    end

    if state.chain > 0 then
        chainText:SetText(string.format("Chain %d  |cffaaaaaa(%.1fs)|r", state.chain, state.chainDs / 10))
    else
        chainText:SetText("|cff808080No chain|r")
    end

    local targetLine = FormatEntries(state.target, STATUS_NAMES, STATUS_COLORS)
    if state.targetName ~= "" then
        targetText:SetText(state.targetName .. ": " .. (targetLine ~= "" and targetLine or "|cff808080-|r"))
    else
        targetText:SetText("|cff808080No enemy|r")
    end

    local teamLine = FormatEntries(state.team, TEAM_STATUS_NAMES, TEAM_STATUS_COLORS)
    teamText:SetText("Team: " .. (teamLine ~= "" and teamLine or "|cff808080-|r"))
end

-- ============================================================================
-- Reaction pop-up
-- ============================================================================

local popup = CreateFrame("Frame", nil, UIParent)
popup:SetWidth(400)
popup:SetHeight(40)
popup:SetPoint("CENTER", UIParent, "CENTER", 0, 160)
popup:Hide()

local popupText = popup:CreateFontString(nil, "OVERLAY", "GameFontNormalHuge")
popupText:SetPoint("CENTER")
popupText:SetTextColor(1, 0.82, 0)

local POPUP_HOLD = 1.2
local POPUP_FADE = 0.8

popup:SetScript("OnUpdate", function(self, elapsed)
    self.elapsed = (self.elapsed or 0) + elapsed
    if self.elapsed > POPUP_HOLD + POPUP_FADE then
        self:Hide()
    elseif self.elapsed > POPUP_HOLD then
        self:SetAlpha(1 - (self.elapsed - POPUP_HOLD) / POPUP_FADE)
    end
end)

local function ShowReaction(reaction, multiplier, chain)
    popupText:SetText(string.format("%s!  |cffffffffx%s|r  |cff66ccffChain %d|r", reaction, multiplier, chain))
    popup.elapsed = 0
    popup:SetAlpha(1)
    popup:Show()
end

-- ============================================================================
-- Messages
-- ============================================================================

local function ParseEntries(str)
    local entries = {}
    if not str or str == "" then
        return entries
    end

    for entry in string.gmatch(str, "[^,]+") do
        local id, value = entry:match("^(%d+)=(%d+)$")
        if id then
            table.insert(entries, { id = tonumber(id), active = true, value = tonumber(value) })
        else
            id, value = entry:match("^(%d+)~(%d+)$")
            if id then
                table.insert(entries, { id = tonumber(id), active = false, value = tonumber(value) })
            end
        end
    end
    return entries
end

local function ParseSlotInfo(payload)
    -- RSLOT:<slot>:<signal spell>:<applies>:<team applies>:<triggers>:<team triggers>:<flags>:<leaves>:<team leaves>:
    --       <signal spell slot 1-8, 0 = none>:<signal kinds>
    local parts = { strsplit(":", payload) }
    local slot = tonumber(parts[2])
    if not slot or slot < 0 or slot >= MAX_SLOTS then
        return
    end

    slotInfo[slot] = {
        signalSpell = tonumber(parts[3]) or 0,
        applies = tonumber(parts[4]) or 0,
        teamApplies = tonumber(parts[5]) or 0,
        triggers = tonumber(parts[6]) or 0,
        teamTriggers = tonumber(parts[7]) or 0,
        flags = tonumber(parts[8]) or 0,
        leaves = tonumber(parts[9]) or 0,
        teamLeaves = tonumber(parts[10]) or 0,
        kinds = tonumber(parts[12]),
    }
    guardians[slot].signalSlot = tonumber(parts[11]) or 0
    RefreshSpellbook()
    RefreshPanel()
    RefreshGlows()
end

local function ParseState(payload)
    -- RSTATE:<chain>:<chain ds>:<ready slot>:<ready reaction>:<team>:<target statuses>:<ready list>:<target name>
    -- ready list: slot=reaction for every guardian whose Signal can fire, comma separated
    local _, chain, chainDs, readySlot, readyReaction, team, target, readyList, targetName = strsplit(":", payload, 9)
    state.ready = {}
    for slot, reaction in string.gmatch(readyList or "", "(%d+)=([^,]+)") do
        state.ready[tonumber(slot)] = reaction
    end
    state.chain = tonumber(chain) or 0
    state.chainDs = tonumber(chainDs) or 0
    state.readySlot = tonumber(readySlot) or -1
    state.readyReaction = readyReaction or ""
    state.team = ParseEntries(team)
    state.target = ParseEntries(target)
    state.targetName = targetName or ""
    RefreshPanel()
    RefreshGlows()
    if CC.OnResonanceState then
        CC.OnResonanceState()
    end
end

-- Shared with Overlay.lua
CC.Resonance = {
    STATUS_NAMES = STATUS_NAMES,
    STATUS_COLORS = STATUS_COLORS,
    TEAM_STATUS_NAMES = TEAM_STATUS_NAMES,
    TEAM_STATUS_COLORS = TEAM_STATUS_COLORS,
    ParseEntries = ParseEntries,
    state = state,
}

function CC.OnResonanceMessage(msg)
    if msg:find("^RSLOT:") then
        ParseSlotInfo(msg)
    elseif msg:find("^RSTATE:") then
        ParseState(msg)
    elseif msg:find("^SIGREADY:") then
        -- SIGREADY:<slot>:<reaction>
        local _, slot, reaction = strsplit(":", msg, 3)
        state.readySlot = tonumber(slot) or -1
        state.readyReaction = reaction or ""
        if state.readySlot >= 0 then
            state.ready[state.readySlot] = state.readyReaction
        end
        RefreshPanel()
        RefreshGlows()
        if CC.OnResonanceState then
            CC.OnResonanceState()
        end
    elseif msg:find("^SIGNAL:") then
        -- SIGNAL:<slot>:<reaction>:<multiplier>:<chain>
        local _, slot, reaction, multiplier, chain = strsplit(":", msg)
        reaction, multiplier, chain = reaction or "", multiplier or "1", tonumber(chain) or 1
        -- That guardian just fired; the next RSTATE has the new ready list
        if tonumber(slot) then
            state.ready[tonumber(slot)] = nil
            RefreshGlows()
        end
        -- Over the hit enemy's nameplate when it has one, else mid-screen
        if not (CC.OnResonanceSignal and CC.OnResonanceSignal(tonumber(slot), reaction, multiplier, chain)) then
            ShowReaction(reaction, multiplier, chain)
        end
    elseif msg:find("^RUNITS:") then
        if CC.OnResonanceUnits then
            CC.OnResonanceUnits(msg)
        end
    end
end

-- ============================================================================
-- Signal guide (hover the Signal star in the guardian spellbook)
-- ============================================================================

-- Must match the ROUTES table in Resonance.cpp (and the README table). Rows are tried in order; first match wins.
-- { Signal, reacts with, reaction, effect, leaves }
local GUIDE_ROUTES = {
    { "Physical", "Chill", "Shatter", "+50%", "Bleed" },
    { "Physical", "Stagger", "Crush", "ignores armor", "Break" },
    { "Physical", "Distracted", "Ambush", "+50%", "Bleed" },
    { "Physical", "Radiance", "Nova", "8 yd holy splash 50%", "Exposed" },
    { "Fire", "Poison", "Combust", "8 yd splash 40%, Poisoned take full", "Burn" },
    { "Fire", "Bleed", "Cauterize", "your bleeds burst as fire", "Burn" },
    { "Fire", "Flux", "Flare", "+35%", "Burn" },
    { "Frost", "Burn", "Thermal Shock", "+75%", "Chill" },
    { "Frost", "Airborne", "Flash Freeze", "root 3s", "Stagger" },
    { "Frost", "Shock", "Superconduct", "+20% physical taken 6s", "Exposed" },
    { "Nature", "Chill", "Conduct", "arcs to 2 enemies for 50%", "Shock" },
    { "Nature", "Pinned", "Overgrowth", "thorns 15%/s while rooted", "Poison" },
    { "Nature", "Airborne", "Skybolt", "second strike 50%", "Shock" },
    { "Shadow", "Terror", "Nightmare", "+40%, fears last 3s longer", "Blight" },
    { "Shadow", "Bleed", "Hemorrhage", "heals you 30% of hit", "Blight" },
    { "Shadow", "Radiance", "Eclipse", "+10% per chain link", "Muted" },
    { "Shadow", "Break", "Ruin", "target healed 50% less for 8s", "Blight" },
    { "Arcane", "Muted", "Overload", "8 yd splash 40%", "Flux" },
    { "Arcane", "Break", "Fracture", "+50%", "Exposed" },
    { "Arcane", "any element", "Prismatic", "+20% per element used (max 3, not Break)", "Flux" },
    { "Holy", "Blight", "Purge", "+20%, team healed 10% of hit", "Radiance" },
    { "Holy", "Burn", "Exorcised", "holy DoT 60% over 6s, dispels a buff", "Radiance" },
    { "Holy", "Stagger", "Penance", "holy hits splash 50% within 10 yd, 4s", "Radiance" },
    { "Holy", "Recovery", "Smite", "+half of team's recent healing", "Ward" },
    { "Heal", "Break", "Second Wind", "team hits on it heal 10%, 6s", "Recovery" },
    { "Heal", "chain 2+", "Encore", "heals whole team for half", "Ward" },
    { "Absorb", "Ward", "Bulwark", "shield bursts for half its size", "Stagger" },
    { "Absorb", "Break", "Bastion", "its hits on your team -20%, 6s", "Ward" },
}

-- Where statuses come from (see Resonance.cpp classification)
local GUIDE_SOURCES = {
    { "Burn", "Fire" },
    { "Chill", "Frost, slows" },
    { "Shock / Poison", "Nature hits / Nature DoTs" },
    { "Break / Bleed", "Physical hits, armor shred / bleeds" },
    { "Blight", "Shadow, drains, diseases" },
    { "Flux", "Arcane, mana drains" },
    { "Radiance", "Holy" },
    { "Stagger", "stuns, incapacitates" },
    { "Pinned", "roots" },
    { "Airborne", "knockbacks" },
    { "Terror", "fears, confuses, charms" },
    { "Muted", "silences, interrupts, disarms" },
    { "Exposed", "damage taken up, resists or stats down" },
    { "Distracted", "taunts" },
    { "Recovery", "heals (team)" },
    { "Ward", "shields, damage reduction (team)" },
    { "Fervor", "haste, damage buffs (team)" },
}

local SIGNAL_COLORS = {
    Physical = "c0a070", Fire = "ff6020", Frost = "80c0ff", Nature = "60d040", Shadow = "a060a0",
    Arcane = "ff80ff", Holy = "ffe080", Heal = "40ff80", Absorb = "80d0ff",
}

local statusColorByName = {}
for i = 0, STATUS_COUNT - 1 do
    statusColorByName[STATUS_NAMES[i]] = STATUS_COLORS[i]
end
for i = 0, TEAM_STATUS_COUNT - 1 do
    statusColorByName[TEAM_STATUS_NAMES[i]] = TEAM_STATUS_COLORS[i]
end

local function ColorStatus(name)
    local color = statusColorByName[name]
    return color and ("|cff" .. color .. name .. "|r") or name
end

-- Must match ResonanceSignalKind order in Resonance.h
local SIGNAL_KIND_BITS = {
    Physical = 0, Fire = 1, Frost = 2, Nature = 3, Shadow = 4, Arcane = 5, Holy = 6, Heal = 7, Absorb = 8,
}

local statusIdByName, teamStatusIdByName = {}, {}
for i = 0, STATUS_COUNT - 1 do
    statusIdByName[STATUS_NAMES[i]] = i
end
for i = 0, TEAM_STATUS_COUNT - 1 do
    teamStatusIdByName[TEAM_STATUS_NAMES[i]] = i
end

-- Names of the summoned guardians whose spells or Signals build this trigger; the Signal's own guardian is marked
local function TeamBuilders(trigger, ownSlot)
    local names = {}
    for j = 0, MAX_SLOTS - 1 do
        local info = slotInfo[j]
        if info and IsSummoned(j) then
            local enemyMask = bit.bor(info.applies, info.leaves)
            local teamMask = bit.bor(info.teamApplies, info.teamLeaves)
            local builds
            if trigger == "any element" then
                builds = bit.band(enemyMask, ELEMENT_MASK) ~= 0
            elseif statusIdByName[trigger] then
                builds = HasBit(enemyMask, statusIdByName[trigger])
            elseif teamStatusIdByName[trigger] then
                builds = HasBit(teamMask, teamStatusIdByName[trigger])
            end
            if builds then
                local g = guardians[j]
                local name = g.guardianName ~= "" and g.guardianName or ("Guardian " .. (j + 1))
                table.insert(names, j == ownSlot and (name .. " (itself)") or name)
            end
        end
    end
    return names
end

-- slot: the guardian whose Signal star is hovered. Shows only that Signal's reactions, who on the team sets each up,
-- and where those statuses come from; holding Shift (or an unknown Signal) shows every reaction.
function CC.ShowSignalGuide(owner, slot)
    local info = slot and slotInfo[slot]
    local kinds = info and info.kinds
    local showAll = IsShiftKeyDown() or not kinds or kinds == 0

    GameTooltip:SetOwner(owner, "ANCHOR_RIGHT")
    local spellName = info and info.signalSpell ~= 0 and GetSpellInfo(info.signalSpell)
    GameTooltip:AddLine(spellName and not showAll and (spellName .. " - Signal") or "Signal Guide", 1, 0.82, 0)
    GameTooltip:AddLine("When the target has a status the Signal reacts with, fire it: the guardian casts it "
        .. "instantly at extra strength, uses up the status and leaves a new one for the next Signal.",
        0.8, 0.8, 0.8, true)
    GameTooltip:AddLine(" ")
    GameTooltip:AddDoubleLine("Signal + status: Reaction", "Effect  >  leaves", 1, 0.82, 0, 1, 0.82, 0)

    local shownTriggers = {}
    local lastSignal
    for _, r in ipairs(GUIDE_ROUTES) do
        if showAll or HasBit(kinds, SIGNAL_KIND_BITS[r[1]]) then
            local signal = r[1] ~= lastSignal and ("|cff" .. SIGNAL_COLORS[r[1]] .. r[1] .. "|r") or "      "
            lastSignal = r[1]
            GameTooltip:AddDoubleLine(
                signal .. " + " .. ColorStatus(r[2]) .. ": |cffffffff" .. r[3] .. "|r",
                r[4] .. "  >  " .. ColorStatus(r[5]),
                0.8, 0.8, 0.8, 0.8, 0.8, 0.8)
            shownTriggers[r[2]] = true

            if not showAll and r[2] ~= "chain 2+" then
                local builders = TeamBuilders(r[2], slot)
                if #builders > 0 then
                    GameTooltip:AddLine("      set up by " .. table.concat(builders, ", "), 0.4, 0.8, 0.4)
                else
                    GameTooltip:AddLine("      none of your guardians sets this up", 0.8, 0.4, 0.4)
                end
            end
        end
    end

    GameTooltip:AddLine(" ")
    GameTooltip:AddLine("Statuses come from", 1, 0.82, 0)
    for _, s in ipairs(GUIDE_SOURCES) do
        local a, b = strsplit("/", s[1])
        a, b = strtrim(a), b and strtrim(b)
        local isElement = (statusIdByName[a] or 99) < 8 or (b and (statusIdByName[b] or 99) < 8)
        if showAll or shownTriggers[a] or (b and shownTriggers[b]) or (shownTriggers["any element"] and isElement) then
            local name = ColorStatus(a) .. (b and (" / " .. ColorStatus(b)) or "")
            GameTooltip:AddDoubleLine(name, s[2], 1, 1, 1, 0.8, 0.8, 0.8)
        end
    end

    if not showAll then
        GameTooltip:AddLine(" ")
        GameTooltip:AddLine("Hold Shift while hovering to see every reaction.", 0.5, 0.5, 0.5)
    end

    GameTooltip:AddLine(" ")
    GameTooltip:AddLine("Each link within the chain window is stronger; links must come from different guardians. "
        .. "Exposed and Fervor add 25% each. Bosses take half until Break is active, and keep Break when a Signal "
        .. "reacts with it. While Break is up your team's physical hits ignore 30% of armor.", 0.6, 0.6, 0.6, true)
    GameTooltip:Show()
end

-- ============================================================================
-- Events
-- ============================================================================

BINDING_HEADER_CCAPTURE = "Creature Capture"
BINDING_NAME_CCAPTURE_SIGNAL = "Fire Signal"
for i = 1, MAX_SLOTS do
    _G["BINDING_NAME_CCAPTURE_SIGNAL" .. i] = "Fire Guardian " .. i .. "'s Signal"
end

local events = CreateFrame("Frame")
events:RegisterEvent("PLAYER_LOGIN")
events:SetScript("OnEvent", function()
    local pos = CreatureCaptureDB.resonancePanel
    if pos then
        panel:ClearAllPoints()
        panel:SetPoint(pos[1], UIParent, pos[2], pos[3], pos[4])
    end
end)
