-- Creature Capture Addon - Multi-Guardian Spellbook UI
-- Supports up to 4 guardian slots with target-based spellbar switching
-- Receives data from server via addon messages (LANG_ADDON whispers)

-- SavedVariables
CreatureCaptureDB = CreatureCaptureDB or {}

-- ============================================================================
-- Data Layer (4 guardian slots)
-- ============================================================================

local MAX_SLOTS = 4

local function NewGuardianData()
    return {
        guardianName = "",
        archetype = 0,  -- 0=DPS, 1=Tank, 2=Healer
        spellSlots = {0, 0, 0, 0, 0, 0, 0, 0},
        signalSlot = 0,  -- spell slot (1-8) fired as the resonance Signal, 0 = none (from RSLOT)
        hasGuardian = false,
        creatureGuid = nil,  -- hex GUID string from server, matches UnitGUID format
        curHP = 0, maxHP = 1,
        curPow = 0, maxPow = 1,
        powType = 0,
        creatureEntry = 0,
        -- Bonus stats (WoW-like stat accumulators)
        bonusStr = 0, bonusAgi = 0, bonusInt = 0, bonusSta = 0,
        bonusAP = 0, bonusSP = 0,
        bonusCritR = 0, bonusDodgeR = 0, bonusParryR = 0,
        bonusHasteR = 0, bonusHitR = 0,
        bonusBlockR = 0, bonusBlockV = 0,
        bonusArmor = 0, bonusWeapDmg = 0,
        bonusResHoly = 0, bonusResFire = 0, bonusResNature = 0,
        bonusResFrost = 0, bonusResShadow = 0, bonusResArcane = 0,
    }
end

local guardians = {}
for i = 0, MAX_SLOTS - 1 do
    guardians[i] = NewGuardianData()
end

local selectedSlot = -1  -- -1 = none selected
local guardianFrames = {}  -- forward declaration; populated after spellbook

-- Shared with Resonance.lua (loaded after this file)
CreatureCapture = CreatureCapture or {}
CreatureCapture.MAX_SLOTS = MAX_SLOTS
CreatureCapture.guardians = guardians
CreatureCapture.guardianFrames = guardianFrames

local ARCHETYPE_NAMES = { [0] = "DPS", [1] = "Tank", [2] = "Healer" }
local ARCHETYPE_COLORS = {
    [0] = {0.8, 0.2, 0.2},   -- DPS = red
    [1] = {0.2, 0.5, 0.8},   -- Tank = blue
    [2] = {0.2, 0.8, 0.3},   -- Healer = green
}

-- ============================================================================
-- Constants
-- ============================================================================

local SLOT_SIZE = 36
local SLOT_GAP = 4
local NUM_SPELL_SLOTS = 8
local TAB_WIDTH = 60
local TAB_HEIGHT = 18
local TAB_GAP = 2
local PANEL_WIDTH = NUM_SPELL_SLOTS * SLOT_SIZE + (NUM_SPELL_SLOTS - 1) * SLOT_GAP + 20
local PANEL_HEIGHT = 95  -- taller to accommodate slot tabs

local BACKDROP_INFO = {
    bgFile = "Interface\\Tooltips\\UI-Tooltip-Background",
    edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
    tile = true, tileSize = 16, edgeSize = 16,
    insets = {left = 4, right = 4, top = 4, bottom = 4},
}

local TAB_BACKDROP = {
    bgFile = "Interface\\Tooltips\\UI-Tooltip-Background",
    edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
    tile = true, tileSize = 8, edgeSize = 8,
    insets = {left = 2, right = 2, top = 2, bottom = 2},
}

-- ============================================================================
-- Helpers
-- ============================================================================

local function MakeMovable(frame, key)
    frame:SetMovable(true)
    frame:EnableMouse(true)
    frame:RegisterForDrag("LeftButton")
    frame:SetScript("OnDragStart", function(self) self:StartMoving() end)
    frame:SetScript("OnDragStop", function(self)
        self:StopMovingOrSizing()
        local point, _, relPoint, x, y = self:GetPoint()
        CreatureCaptureDB[key] = {point, relPoint, x, y}
    end)
end

local function RestorePosition(frame, key)
    local pos = CreatureCaptureDB[key]
    if pos then
        frame:ClearAllPoints()
        frame:SetPoint(pos[1], UIParent, pos[2], pos[3], pos[4])
    end
end

-- Helper: find unit token for a GUID by scanning known unit IDs
local function FindUnitTokenByGuid(guid)
    if not guid then return nil end
    -- Check common unit tokens that guardians/minions might appear under
    local tokens = {"pet", "target", "focus", "mouseover"}
    for _, token in ipairs(tokens) do
        if UnitGUID(token) == guid then return token end
    end
    -- Check party/raid pets
    for i = 1, 4 do
        local token = "partypet" .. i
        if UnitGUID(token) == guid then return token end
    end
    return nil
end

-- Helper: find a spell's spellbook index by spell ID
local function FindSpellBookIndex(targetSpellId)
    local i = 1
    while true do
        local name = GetSpellName(i, BOOKTYPE_SPELL)
        if not name then break end
        local link = GetSpellLink(i, BOOKTYPE_SPELL)
        if link then
            local id = tonumber(link:match("spell:(%d+)"))
            if id == targetSpellId then
                return i
            end
        end
        i = i + 1
    end
    return nil
end

-- Helper: get spell ID from cursor info
local function GetSpellIdFromCursor()
    local infoType, id, subType = GetCursorInfo()
    if infoType == "spell" then
        local name = GetSpellName(id, subType)
        if name then
            local link = GetSpellLink(id, subType)
            if link then
                local spellId = tonumber(link:match("spell:(%d+)"))
                return spellId, name
            end
        end
    end
    return nil, nil
end

-- Helper: get currently selected slot data
local function GetSelectedData()
    if selectedSlot >= 0 and selectedSlot < MAX_SLOTS then
        return guardians[selectedSlot]
    end
    return nil
end

local CancelSwapMode  -- forward declaration; defined after slotButtons

-- ============================================================================
-- Main Panel: Spellbook
-- ============================================================================

local spellbook = CreateFrame("Frame", "CaptureSpellbook", UIParent)
spellbook:SetWidth(PANEL_WIDTH)
spellbook:SetHeight(PANEL_HEIGHT)
spellbook:SetPoint("BOTTOM", UIParent, "BOTTOM", 0, 180)
spellbook:SetBackdrop(BACKDROP_INFO)
spellbook:SetBackdropColor(0.05, 0.1, 0.12, 0.9)
spellbook:SetBackdropBorderColor(0.15, 0.45, 0.45, 1)
spellbook:SetFrameStrata("MEDIUM")
MakeMovable(spellbook, "spellbook")
spellbook:SetScript("OnHide", function() if CancelSwapMode then CancelSwapMode() end end)
spellbook:Hide()

-- Title
local titleText = spellbook:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
titleText:SetPoint("TOPLEFT", spellbook, "TOPLEFT", 10, -6)
titleText:SetText("Guardian Spellbook")
titleText:SetTextColor(0.3, 0.7, 0.7)

-- Archetype label (right side of title)
local archLabel = spellbook:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
archLabel:SetPoint("TOPRIGHT", spellbook, "TOPRIGHT", -10, -6)
archLabel:SetText("")
archLabel:SetTextColor(0.6, 0.6, 0.6)

-- ============================================================================
-- Slot Indicator Tabs (above the spellbar)
-- ============================================================================

local slotTabs = {}

for i = 0, MAX_SLOTS - 1 do
    local tab = CreateFrame("Button", "CaptureSlotTab" .. i, spellbook)
    tab:SetWidth(TAB_WIDTH)
    tab:SetHeight(TAB_HEIGHT)
    tab:SetPoint("TOPLEFT", spellbook, "TOPLEFT", 10 + i * (TAB_WIDTH + TAB_GAP), -18)
    tab:SetBackdrop(TAB_BACKDROP)
    tab:SetBackdropColor(0.1, 0.1, 0.1, 0.8)
    tab:SetBackdropBorderColor(0.3, 0.3, 0.3, 0.8)

    local tabText = tab:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
    tabText:SetPoint("CENTER")
    tabText:SetText("[" .. (i + 1) .. "]")
    tabText:SetTextColor(0.5, 0.5, 0.5)
    tab.text = tabText

    tab:SetScript("OnClick", function()
        if guardians[i].hasGuardian then
            CancelSwapMode()
            selectedSlot = i
            RefreshSpellbook()
        end
    end)

    tab:SetScript("OnEnter", function(self)
        if guardians[i].hasGuardian then
            GameTooltip:SetOwner(self, "ANCHOR_TOP")
            local g = guardians[i]
            local archName = ARCHETYPE_NAMES[g.archetype] or "DPS"
            GameTooltip:SetText(g.guardianName .. " (" .. archName .. ")")
            if g.creatureGuid then
                GameTooltip:AddLine("Click or target to select", 0.7, 0.7, 0.7)
            else
                GameTooltip:AddLine("Stored in Tesseract", 0.7, 0.7, 0.7)
            end
            GameTooltip:Show()
        end
    end)

    tab:SetScript("OnLeave", function()
        GameTooltip:Hide()
    end)

    slotTabs[i] = tab
end

-- ============================================================================
-- Confirmation Dialogs
-- ============================================================================

StaticPopupDialogs["CCAPTURE_UNLEARN_SLOT"] = {
    text = "Unlearn %s from slot %s?",
    button1 = "Yes",
    button2 = "No",
    OnAccept = function(self, slotData)
        SendChatMessage(".capture unlearn " .. slotData.slot, "SAY")
    end,
    timeout = 0,
    whileDead = true,
    hideOnEscape = true,
}

StaticPopupDialogs["CCAPTURE_TEACH_SLOT"] = {
    text = "Teach %s to %s?",
    button1 = "Yes",
    button2 = "No",
    OnAccept = function(self, teachData)
        SendChatMessage(".capture teach " .. teachData.slot .. " " .. teachData.spellId, "SAY")
    end,
    timeout = 0,
    whileDead = true,
    hideOnEscape = true,
}

-- ============================================================================
-- Spell Slot Buttons
-- ============================================================================

local slotButtons = {}
local xButtons = {}
local swapSourceSlot = nil  -- slot index (1-8) when in two-click swap mode

local function SetSlotSwapHighlight(slotIdx, active)
    local btn = slotButtons[slotIdx]
    if not btn then return end
    if active then
        btn.border:SetVertexColor(1, 0.8, 0)
        btn.border:SetAlpha(1.0)
    else
        btn.border:SetVertexColor(1, 1, 1)
        btn.border:SetAlpha(0.6)
    end
end

CancelSwapMode = function()
    if swapSourceSlot then
        SetSlotSwapHighlight(swapSourceSlot, false)
        swapSourceSlot = nil
    end
end

for i = 1, NUM_SPELL_SLOTS do
    local slotBtn = CreateFrame("Button", "CaptureSpellSlot" .. i, spellbook)
    slotBtn:SetWidth(SLOT_SIZE)
    slotBtn:SetHeight(SLOT_SIZE)
    slotBtn:SetPoint("TOPLEFT", spellbook, "TOPLEFT", 10 + (i - 1) * (SLOT_SIZE + SLOT_GAP), -38)

    -- Border texture
    local border = slotBtn:CreateTexture(nil, "OVERLAY")
    border:SetTexture("Interface\\Buttons\\UI-ActionButton-Border")
    border:SetBlendMode("ADD")
    border:SetAlpha(0.6)
    border:SetWidth(SLOT_SIZE * 1.7)
    border:SetHeight(SLOT_SIZE * 1.7)
    border:SetPoint("CENTER", slotBtn, "CENTER")
    slotBtn.border = border

    -- Icon texture
    local icon = slotBtn:CreateTexture(nil, "ARTWORK")
    icon:SetAllPoints()
    icon:SetTexture("Interface\\Icons\\INV_Misc_QuestionMark")
    slotBtn.icon = icon

    -- Empty slot background
    local emptyBg = slotBtn:CreateTexture(nil, "BACKGROUND")
    emptyBg:SetAllPoints()
    emptyBg:SetTexture("Interface\\PaperDoll\\UI-Backpack-EmptySlot")
    emptyBg:SetAlpha(0.5)
    slotBtn.emptyBg = emptyBg

    -- Slot number label
    local numLabel = slotBtn:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
    numLabel:SetPoint("BOTTOMRIGHT", slotBtn, "BOTTOMRIGHT", -2, 2)
    numLabel:SetText(i)
    numLabel:SetTextColor(0.7, 0.7, 0.7, 0.5)

    -- Signal marker: a star below the slot holding the guardian's Signal spell; hover it for the Signal guide
    local star = CreateFrame("Frame", nil, slotBtn)
    star:SetWidth(14)
    star:SetHeight(14)
    star:SetPoint("TOP", slotBtn, "BOTTOM", 0, -2)
    local starTex = star:CreateTexture(nil, "OVERLAY")
    starTex:SetAllPoints()
    starTex:SetTexture("Interface\\TargetingFrame\\UI-RaidTargetingIcon_1")
    star:EnableMouse(true)
    star:SetScript("OnEnter", function(self)
        if CreatureCapture.ShowSignalGuide then
            CreatureCapture.ShowSignalGuide(self, selectedSlot)
        end
    end)
    star:SetScript("OnLeave", function() GameTooltip:Hide() end)
    star:Hide()
    slotBtn.signalStar = star

    slotBtn:EnableMouse(true)
    slotBtn:RegisterForDrag("LeftButton")
    slotBtn:RegisterForClicks("LeftButtonUp", "RightButtonUp")

    -- Drop ON slot: teach a spell from cursor
    slotBtn:SetScript("OnReceiveDrag", function(self)
        if InCombatLockdown() then return end
        local d = GetSelectedData()
        if not d then CancelSwapMode(); return end
        local spellId, spellName = GetSpellIdFromCursor()
        if spellId and spellName then
            CancelSwapMode()
            ClearCursor()
            local dialog = StaticPopup_Show("CCAPTURE_TEACH_SLOT",
                spellName .. " (slot " .. i .. ")", d.guardianName)
            if dialog then
                dialog.data = {slot = i, spellId = spellId}
            end
        end
    end)

    -- Right click: make this slot the guardian's Signal, or clear it if it already is (works in combat).
    -- Left click: teach (cursor has spell), complete swap, or enter swap mode
    slotBtn:SetScript("OnClick", function(self, button)
        if button == "RightButton" then
            CancelSwapMode()
            if selectedSlot < 0 then return end
            local d = GetSelectedData()
            -- The server reports empty slots and spells that cannot be a Signal in chat
            local spellSlot = (d and d.signalSlot == i) and 0 or i
            SendChatMessage(".capture signal " .. spellSlot .. " " .. (selectedSlot + 1), "SAY")
            return
        end

        if InCombatLockdown() then return end
        local d = GetSelectedData()
        if not d then CancelSwapMode(); return end

        local spellId, spellName = GetSpellIdFromCursor()
        if spellId and spellName then
            -- Cursor has a player spell: teach it
            CancelSwapMode()
            ClearCursor()
            local dialog = StaticPopup_Show("CCAPTURE_TEACH_SLOT",
                spellName .. " (slot " .. i .. ")", d.guardianName)
            if dialog then
                dialog.data = {slot = i, spellId = spellId}
            end
        elseif swapSourceSlot then
            if swapSourceSlot == i then
                -- Clicked the same slot: cancel
                CancelSwapMode()
            else
                -- Clicked a different slot: complete swap
                local src = swapSourceSlot
                CancelSwapMode()
                local tmp = d.spellSlots[src]
                d.spellSlots[src] = d.spellSlots[i]
                d.spellSlots[i] = tmp
                RefreshSpellbook()
                SendChatMessage(".capture swap " .. src .. " " .. i, "SAY")
            end
        elseif d.spellSlots[i] > 0 then
            -- No swap pending and slot is filled: enter swap mode
            swapSourceSlot = i
            SetSlotSwapHighlight(i, true)
        end
    end)

    -- Hover: tooltip + X button
    slotBtn:SetScript("OnEnter", function(self)
        local d = GetSelectedData()
        if d then
            local spellId = d.spellSlots[i]
            if spellId > 0 then
                GameTooltip:SetOwner(self, "ANCHOR_RIGHT")
                GameTooltip:SetHyperlink("spell:" .. spellId)
                if d.signalSlot == i then
                    GameTooltip:AddLine("Signal spell - right-click to clear", 1, 0.82, 0)
                else
                    GameTooltip:AddLine("Right-click: make this the Signal", 0.6, 0.6, 0.6)
                end
                GameTooltip:Show()
                xButtons[i]:Show()
            end
        end
    end)
    slotBtn:SetScript("OnLeave", function(self)
        GameTooltip:Hide()
        local xBtn = xButtons[i]
        if xBtn then
            xBtn.hideTimer = 0.15
        end
    end)

    slotButtons[i] = slotBtn

    -- X (unlearn) button
    local xBtn = CreateFrame("Button", "CaptureSpellX" .. i, spellbook)
    xBtn:SetWidth(14)
    xBtn:SetHeight(14)
    xBtn:SetPoint("TOPRIGHT", slotBtn, "TOPRIGHT", 3, 3)
    xBtn:SetFrameLevel(slotBtn:GetFrameLevel() + 2)
    xBtn.mouseOver = false

    local xBg = xBtn:CreateTexture(nil, "BACKGROUND")
    xBg:SetAllPoints()
    xBg:SetTexture("Interface\\TargetingFrame\\UI-StatusBar")
    xBg:SetVertexColor(0.6, 0.1, 0.1, 0.9)

    local xText = xBtn:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
    xText:SetPoint("CENTER")
    xText:SetText("X")
    xText:SetTextColor(1, 0.3, 0.3)

    xBtn:SetScript("OnEnter", function(self)
        self.mouseOver = true
        self.hideTimer = nil
        xBg:SetVertexColor(0.8, 0.1, 0.1, 1.0)
    end)
    xBtn:SetScript("OnLeave", function(self)
        self.mouseOver = false
        xBg:SetVertexColor(0.6, 0.1, 0.1, 0.9)
        self:Hide()
    end)
    xBtn:SetScript("OnUpdate", function(self, elapsed)
        if self.hideTimer then
            self.hideTimer = self.hideTimer - elapsed
            if self.hideTimer <= 0 then
                self.hideTimer = nil
                if not self.mouseOver then
                    self:Hide()
                end
            end
        end
    end)
    xBtn:SetScript("OnClick", function()
        local d = GetSelectedData()
        if not d then return end
        local spellId = d.spellSlots[i]
        local spellName = "this spell"
        if spellId > 0 then
            local name = GetSpellInfo(spellId)
            if name then spellName = name end
        end
        local dialog = StaticPopup_Show("CCAPTURE_UNLEARN_SLOT", spellName, tostring(i))
        if dialog then
            dialog.data = {slot = i}
        end
    end)
    xBtn:Hide()

    xButtons[i] = xBtn
end

-- ============================================================================
-- Refresh UI
-- ============================================================================

function RefreshSpellbook()
    -- Update slot tabs
    local anyGuardian = false
    for i = 0, MAX_SLOTS - 1 do
        local tab = slotTabs[i]
        local g = guardians[i]

        if g.hasGuardian then
            anyGuardian = true
            local archColor = ARCHETYPE_COLORS[g.archetype] or ARCHETYPE_COLORS[0]
            local shortName = g.guardianName ~= "" and g.guardianName:sub(1, 6) or ("[" .. (i + 1) .. "]")
            tab.text:SetText("[" .. (i + 1) .. "] " .. shortName)

            if i == selectedSlot then
                -- Active tab
                tab:SetBackdropColor(archColor[1] * 0.3, archColor[2] * 0.3, archColor[3] * 0.3, 0.9)
                tab:SetBackdropBorderColor(archColor[1], archColor[2], archColor[3], 1)
                tab.text:SetTextColor(1, 1, 1)
            else
                -- Inactive but occupied
                tab:SetBackdropColor(0.1, 0.1, 0.1, 0.8)
                tab:SetBackdropBorderColor(archColor[1] * 0.5, archColor[2] * 0.5, archColor[3] * 0.5, 0.8)
                tab.text:SetTextColor(0.6, 0.6, 0.6)
            end
        else
            tab.text:SetText("[" .. (i + 1) .. "]")
            tab:SetBackdropColor(0.05, 0.05, 0.05, 0.5)
            tab:SetBackdropBorderColor(0.2, 0.2, 0.2, 0.5)
            tab.text:SetTextColor(0.3, 0.3, 0.3)
        end
    end

    if not anyGuardian then
        spellbook:Hide()
        return
    end

    local d = GetSelectedData()
    if not d or not d.hasGuardian then
        -- Auto-select first occupied slot
        for i = 0, MAX_SLOTS - 1 do
            if guardians[i].hasGuardian then
                selectedSlot = i
                d = guardians[i]
                break
            end
        end
        if not d or not d.hasGuardian then
            spellbook:Hide()
            return
        end
        -- Re-update tabs for the new selection
        for i = 0, MAX_SLOTS - 1 do
            local tab = slotTabs[i]
            local g = guardians[i]
            if g.hasGuardian then
                local archColor = ARCHETYPE_COLORS[g.archetype] or ARCHETYPE_COLORS[0]
                if i == selectedSlot then
                    tab:SetBackdropColor(archColor[1] * 0.3, archColor[2] * 0.3, archColor[3] * 0.3, 0.9)
                    tab:SetBackdropBorderColor(archColor[1], archColor[2], archColor[3], 1)
                    tab.text:SetTextColor(1, 1, 1)
                else
                    tab:SetBackdropColor(0.1, 0.1, 0.1, 0.8)
                    tab:SetBackdropBorderColor(archColor[1] * 0.5, archColor[2] * 0.5, archColor[3] * 0.5, 0.8)
                    tab.text:SetTextColor(0.6, 0.6, 0.6)
                end
            end
        end
    end

    -- Update title
    titleText:SetText((d.guardianName ~= "" and d.guardianName or "Guardian") .. " Spellbook")

    -- Update archetype label
    local archName = ARCHETYPE_NAMES[d.archetype] or "DPS"
    local archColor = ARCHETYPE_COLORS[d.archetype] or ARCHETYPE_COLORS[0]
    archLabel:SetText(archName)
    archLabel:SetTextColor(archColor[1], archColor[2], archColor[3])

    -- Update spell slots
    for i = 1, NUM_SPELL_SLOTS do
        local spellId = d.spellSlots[i]
        local btn = slotButtons[i]

        if spellId > 0 then
            local _, _, icon = GetSpellInfo(spellId)
            btn.icon:SetTexture(icon or "Interface\\Icons\\INV_Misc_QuestionMark")
            btn.icon:Show()
            btn.emptyBg:Hide()
        else
            btn.icon:SetTexture(nil)
            btn.icon:Hide()
            btn.emptyBg:Show()
        end

        if spellId > 0 and d.signalSlot == i then
            btn.signalStar:Show()
        else
            btn.signalStar:Hide()
        end
    end

end

-- ============================================================================
-- Target-based spellbar switching
-- ============================================================================

local function OnTargetChanged()
    local targetGuid = UnitGUID("target")

    -- Update guardian frame target highlights
    RefreshGuardianFrames()

    if not targetGuid then
        selectedSlot = -1
        spellbook:Hide()
        return
    end

    for i = 0, MAX_SLOTS - 1 do
        local g = guardians[i]
        if g.hasGuardian and g.creatureGuid and g.creatureGuid == targetGuid then
            if selectedSlot ~= i then
                selectedSlot = i
                RefreshSpellbook()
            end
            spellbook:Show()
            return
        end
    end
    -- Targeting something that isn't a guardian: hide spellbar
    selectedSlot = -1
    spellbook:Hide()
end

-- ============================================================================
-- Message Parsers (slot-aware)
-- ============================================================================

local function ParseSpells(payload)
    -- SPELLS:<slot>:<id1>:<id2>:...:<id8>
    local parts = {strsplit(":", payload)}
    -- parts[1] = "SPELLS", parts[2] = slot, parts[3..10] = spell IDs
    local slot = tonumber(parts[2])
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    local g = guardians[slot]
    for i = 1, NUM_SPELL_SLOTS do
        g.spellSlots[i] = tonumber(parts[i + 2]) or 0
    end
    g.hasGuardian = true

    RefreshSpellbook()
end

local function ParseArchetype(payload)
    -- ARCH:<slot>:<archetype>
    local parts = {strsplit(":", payload)}
    local slot = tonumber(parts[2])
    local archetype = tonumber(parts[3])
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    guardians[slot].archetype = archetype or 0
    RefreshSpellbook()
end

local function ParseName(payload)
    -- NAME:<slot>:<name>
    local _, slotStr, name = strsplit(":", payload, 3)
    local slot = tonumber(slotStr)
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    guardians[slot].guardianName = name or ""
    guardians[slot].hasGuardian = true

    RefreshSpellbook()
    RefreshGuardianFrames()
end

local function ParseGuid(payload)
    -- GUID:<slot>:<hexGuidString>
    local _, slotStr, guidStr = strsplit(":", payload, 3)
    local slot = tonumber(slotStr)
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    guardians[slot].creatureGuid = guidStr or nil
    guardians[slot].hasGuardian = true

    RefreshGuardianFrames()
end

local function ParseDismiss(payload)
    -- DISMISS:<slot>
    local _, slotStr = strsplit(":", payload)
    local slot = tonumber(slotStr)
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    -- Clear GUID but keep data (stored in tesseract)
    guardians[slot].creatureGuid = nil

    RefreshSpellbook()
    RefreshGuardianFrames()
end

local function ParseHealthPower(payload)
    -- HPOW:<slot>:<curHP>:<maxHP>:<curPow>:<maxPow>:<powType>
    local parts = {strsplit(":", payload)}
    local slot = tonumber(parts[2])
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    local g = guardians[slot]
    g.curHP = tonumber(parts[3]) or 0
    g.maxHP = tonumber(parts[4]) or 1
    g.curPow = tonumber(parts[5]) or 0
    g.maxPow = tonumber(parts[6]) or 1
    g.powType = tonumber(parts[7]) or 0

    RefreshGuardianFrames()
end

local function ParseEntry(payload)
    -- ENTRY:<slot>:<creatureEntry>
    local parts = {strsplit(":", payload)}
    local slot = tonumber(parts[2])
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    guardians[slot].creatureEntry = tonumber(parts[3]) or 0
    RefreshGuardianFrames()
end

local function ParseBonus(payload)
    -- BONUS:<slot>:<str>:<agi>:<int>:<sta>:<ap>:<sp>:<critR>:<dodgeR>:<parryR>:<hasteR>:<hitR>:<blockR>:<blockV>:<armor>:<weapDmg>:<resH>:<resF>:<resN>:<resFr>:<resS>:<resA>
    local parts = {strsplit(":", payload)}
    local slot = tonumber(parts[2])
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    local g = guardians[slot]
    g.bonusStr       = tonumber(parts[3]) or 0
    g.bonusAgi       = tonumber(parts[4]) or 0
    g.bonusInt       = tonumber(parts[5]) or 0
    g.bonusSta       = tonumber(parts[6]) or 0
    g.bonusAP        = tonumber(parts[7]) or 0
    g.bonusSP        = tonumber(parts[8]) or 0
    g.bonusCritR     = tonumber(parts[9]) or 0
    g.bonusDodgeR    = tonumber(parts[10]) or 0
    g.bonusParryR    = tonumber(parts[11]) or 0
    g.bonusHasteR    = tonumber(parts[12]) or 0
    g.bonusHitR      = tonumber(parts[13]) or 0
    g.bonusBlockR    = tonumber(parts[14]) or 0
    g.bonusBlockV    = tonumber(parts[15]) or 0
    g.bonusArmor     = tonumber(parts[16]) or 0
    g.bonusWeapDmg   = tonumber(parts[17]) or 0
    g.bonusResHoly   = tonumber(parts[18]) or 0
    g.bonusResFire   = tonumber(parts[19]) or 0
    g.bonusResNature = tonumber(parts[20]) or 0
    g.bonusResFrost  = tonumber(parts[21]) or 0
    g.bonusResShadow = tonumber(parts[22]) or 0
    g.bonusResArcane = tonumber(parts[23]) or 0

    RefreshGuardianFrames()
end

-- Feed confirmation data (stored between popup show and accept)
local feedData = {}

local function BuildFeedPreviewText(itemLink, guardName, preview)
    local lines = {"Feed " .. (itemLink or "item") .. " to " .. guardName .. "?"}
    table.insert(lines, "The item will be destroyed.")
    table.insert(lines, "")
    table.insert(lines, "Expected stat gains:")
    local any = false
    if preview.str > 0 then table.insert(lines, "  +" .. preview.str .. " Strength"); any = true end
    if preview.agi > 0 then table.insert(lines, "  +" .. preview.agi .. " Agility"); any = true end
    if preview.int > 0 then table.insert(lines, "  +" .. preview.int .. " Intellect"); any = true end
    if preview.sta > 0 then table.insert(lines, "  +" .. preview.sta .. " Stamina"); any = true end
    if preview.ap > 0 then table.insert(lines, "  +" .. preview.ap .. " Attack Power"); any = true end
    if preview.sp > 0 then table.insert(lines, "  +" .. preview.sp .. " Spell Power"); any = true end
    if preview.critR > 0 then table.insert(lines, "  +" .. preview.critR .. " Crit Rating"); any = true end
    if preview.dodgeR > 0 then table.insert(lines, "  +" .. preview.dodgeR .. " Dodge Rating"); any = true end
    if preview.parryR > 0 then table.insert(lines, "  +" .. preview.parryR .. " Parry Rating"); any = true end
    if preview.hasteR > 0 then table.insert(lines, "  +" .. preview.hasteR .. " Haste Rating"); any = true end
    if preview.hitR > 0 then table.insert(lines, "  +" .. preview.hitR .. " Hit Rating"); any = true end
    if preview.blockR > 0 then table.insert(lines, "  +" .. preview.blockR .. " Block Rating"); any = true end
    if preview.blockV > 0 then table.insert(lines, "  +" .. preview.blockV .. " Block Value"); any = true end
    if preview.armor > 0 then table.insert(lines, "  +" .. preview.armor .. " Armor"); any = true end
    if preview.weapDmg > 0 then table.insert(lines, string.format("  +%.1f Weapon Damage", preview.weapDmg)); any = true end
    if preview.resHoly > 0 then table.insert(lines, "  +" .. preview.resHoly .. " Holy Res"); any = true end
    if preview.resFire > 0 then table.insert(lines, "  +" .. preview.resFire .. " Fire Res"); any = true end
    if preview.resNature > 0 then table.insert(lines, "  +" .. preview.resNature .. " Nature Res"); any = true end
    if preview.resFrost > 0 then table.insert(lines, "  +" .. preview.resFrost .. " Frost Res"); any = true end
    if preview.resShadow > 0 then table.insert(lines, "  +" .. preview.resShadow .. " Shadow Res"); any = true end
    if preview.resArcane > 0 then table.insert(lines, "  +" .. preview.resArcane .. " Arcane Res"); any = true end
    if not any then
        table.insert(lines, "  (no stat gains)")
    end
    return table.concat(lines, "\n")
end

local function ParseFeedPreview(payload)
    -- FEEDPREVIEW:<slot>:<itemEntry>:<str>:<agi>:<int>:<sta>:<ap>:<sp>:<critR>:<dodgeR>:<parryR>:<hasteR>:<hitR>:<blockR>:<blockV>:<armor>:<weapDmg>:<resH>:<resF>:<resN>:<resFr>:<resS>:<resA>
    local parts = {strsplit(":", payload)}
    local slot = tonumber(parts[2])
    local itemEntry = tonumber(parts[3])
    if not slot or not itemEntry then return end

    local preview = {
        str       = tonumber(parts[4]) or 0,
        agi       = tonumber(parts[5]) or 0,
        int       = tonumber(parts[6]) or 0,
        sta       = tonumber(parts[7]) or 0,
        ap        = tonumber(parts[8]) or 0,
        sp        = tonumber(parts[9]) or 0,
        critR     = tonumber(parts[10]) or 0,
        dodgeR    = tonumber(parts[11]) or 0,
        parryR    = tonumber(parts[12]) or 0,
        hasteR    = tonumber(parts[13]) or 0,
        hitR      = tonumber(parts[14]) or 0,
        blockR    = tonumber(parts[15]) or 0,
        blockV    = tonumber(parts[16]) or 0,
        armor     = tonumber(parts[17]) or 0,
        weapDmg   = tonumber(parts[18]) or 0,
        resHoly   = tonumber(parts[19]) or 0,
        resFire   = tonumber(parts[20]) or 0,
        resNature = tonumber(parts[21]) or 0,
        resFrost  = tonumber(parts[22]) or 0,
        resShadow = tonumber(parts[23]) or 0,
        resArcane = tonumber(parts[24]) or 0,
    }

    local g = guardians[slot]
    local guardName = (g and g.guardianName ~= "") and g.guardianName or "Guardian"

    -- Get item link from saved feed data or fallback
    local itemLink = feedData.itemLink or ("Item #" .. itemEntry)

    feedData.itemEntry = itemEntry
    local text = BuildFeedPreviewText(itemLink, guardName, preview)
    StaticPopup_Show("CCAPTURE_FEED_CONFIRM", text)
end

local function ParseClear(payload)
    -- CLEAR:<slot>
    local _, slotStr = strsplit(":", payload)
    local slot = tonumber(slotStr)
    if not slot or slot < 0 or slot >= MAX_SLOTS then return end

    -- Fully reset slot
    guardians[slot] = NewGuardianData()

    -- If this was the selected slot, pick another
    if selectedSlot == slot then
        selectedSlot = -1
        for i = 0, MAX_SLOTS - 1 do
            if guardians[i].hasGuardian then
                selectedSlot = i
                break
            end
        end
    end

    RefreshSpellbook()
    RefreshGuardianFrames()
end

-- ============================================================================
-- Item Feeding Helpers
-- ============================================================================

-- Find an item in player bags by itemId, returns bag, slot
local function FindItemInBags(itemId)
    for bag = 0, 4 do
        local numSlots = GetContainerNumSlots(bag)
        for slot = 1, numSlots do
            local link = GetContainerItemLink(bag, slot)
            if link then
                local id = tonumber(link:match("item:(%d+)"))
                if id == itemId then
                    return bag, slot
                end
            end
        end
    end
    return nil, nil
end

StaticPopupDialogs["CCAPTURE_FEED_CONFIRM"] = {
    text = "%s",
    button1 = "Feed",
    button2 = "Cancel",
    OnAccept = function()
        if feedData.itemEntry then
            SendChatMessage(".capture feed " .. feedData.itemEntry, "SAY")
        end
    end,
    timeout = 0,
    whileDead = true,
    hideOnEscape = true,
}

-- ============================================================================
-- Guardian Unit Frames (focus-style, below minimap)
-- ============================================================================

local GFRAME_WIDTH = 130
local GFRAME_HEIGHT = 42
local GFRAME_GAP = 4
local GFRAME_BAR_HEIGHT = 10
local GFRAME_PORTRAIT_SIZE = 36

local GFRAME_BACKDROP = {
    bgFile = "Interface\\Tooltips\\UI-Tooltip-Background",
    edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
    tile = true, tileSize = 16, edgeSize = 12,
    insets = {left = 2, right = 2, top = 2, bottom = 2},
}

-- Power type colors: 0=mana(blue), 1=rage(red), 2=focus(orange), 3=energy(yellow)
local POWER_COLORS = {
    [0] = {0.0, 0.0, 1.0},    -- Mana = blue
    [1] = {1.0, 0.0, 0.0},    -- Rage = red
    [2] = {1.0, 0.5, 0.0},    -- Focus = orange
    [3] = {1.0, 1.0, 0.0},    -- Energy = yellow
}

for i = 0, MAX_SLOTS - 1 do
    local f = CreateFrame("Button", "CaptureGuardianFrame" .. i, UIParent, "SecureActionButtonTemplate")
    f:SetWidth(GFRAME_WIDTH)
    f:SetHeight(GFRAME_HEIGHT)
    f:SetPoint("TOPRIGHT", MinimapCluster, "BOTTOMRIGHT", 0, -(i * (GFRAME_HEIGHT + GFRAME_GAP)))
    f:SetBackdrop(GFRAME_BACKDROP)
    f:SetBackdropColor(0.05, 0.05, 0.08, 0.85)
    f:SetBackdropBorderColor(0.3, 0.3, 0.3, 0.8)
    f:SetFrameStrata("HIGH")
    f:SetAttribute("type", "macro")
    f:SetAttribute("macrotext", "")
    f:RegisterForClicks("LeftButtonUp")
    -- Drag with right button so left click can target via secure macro
    f:SetMovable(true)
    f:EnableMouse(true)
    f:RegisterForDrag("RightButton")
    f:SetScript("OnDragStart", function(self) self:StartMoving() end)
    f:SetScript("OnDragStop", function(self)
        self:StopMovingOrSizing()
        local point, _, relPoint, x, y = self:GetPoint()
        CreatureCaptureDB["guardianFrame" .. i] = {point, relPoint, x, y}
    end)
    f:Hide()

    -- 3D portrait
    local portrait = CreateFrame("PlayerModel", nil, f)
    portrait:SetWidth(GFRAME_PORTRAIT_SIZE)
    portrait:SetHeight(GFRAME_PORTRAIT_SIZE)
    portrait:SetPoint("LEFT", f, "LEFT", 3, 0)
    f.portrait = portrait

    -- Name text
    local name = f:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
    name:SetPoint("TOPLEFT", portrait, "TOPRIGHT", 4, -1)
    name:SetPoint("RIGHT", f, "RIGHT", -3, 0)
    name:SetJustifyH("LEFT")
    name:SetTextColor(1, 1, 1)
    name:SetText("")
    f.nameText = name

    -- Health bar
    local hpBar = CreateFrame("StatusBar", nil, f)
    hpBar:SetHeight(GFRAME_BAR_HEIGHT)
    hpBar:SetPoint("TOPLEFT", portrait, "TOPRIGHT", 4, -12)
    hpBar:SetPoint("RIGHT", f, "RIGHT", -4, 0)
    hpBar:SetStatusBarTexture("Interface\\TargetingFrame\\UI-StatusBar")
    hpBar:SetMinMaxValues(0, 1)
    hpBar:SetValue(1)
    hpBar:SetStatusBarColor(0.0, 0.8, 0.0)

    local hpBg = hpBar:CreateTexture(nil, "BACKGROUND")
    hpBg:SetAllPoints()
    hpBg:SetTexture("Interface\\TargetingFrame\\UI-StatusBar")
    hpBg:SetVertexColor(0.15, 0.15, 0.15, 0.8)

    local hpText = hpBar:CreateFontString(nil, "OVERLAY")
    hpText:SetFont("Fonts\\FRIZQT__.TTF", 8, "OUTLINE")
    hpText:SetPoint("CENTER", hpBar)
    hpText:SetTextColor(1, 1, 1)
    f.hpBar = hpBar
    f.hpText = hpText

    -- Power bar
    local powBar = CreateFrame("StatusBar", nil, f)
    powBar:SetHeight(GFRAME_BAR_HEIGHT - 3)
    powBar:SetPoint("TOPLEFT", hpBar, "BOTTOMLEFT", 0, -1)
    powBar:SetPoint("RIGHT", f, "RIGHT", -4, 0)
    powBar:SetStatusBarTexture("Interface\\TargetingFrame\\UI-StatusBar")
    powBar:SetMinMaxValues(0, 1)
    powBar:SetValue(1)
    powBar:SetStatusBarColor(0.0, 0.0, 1.0)

    local powBg = powBar:CreateTexture(nil, "BACKGROUND")
    powBg:SetAllPoints()
    powBg:SetTexture("Interface\\TargetingFrame\\UI-StatusBar")
    powBg:SetVertexColor(0.15, 0.15, 0.15, 0.8)
    f.powBar = powBar

    -- Target highlight glow
    local highlight = f:CreateTexture(nil, "OVERLAY")
    highlight:SetTexture("Interface\\Buttons\\UI-ActionButton-Border")
    highlight:SetBlendMode("ADD")
    highlight:SetPoint("TOPLEFT", f, "TOPLEFT", -8, 8)
    highlight:SetPoint("BOTTOMRIGHT", f, "BOTTOMRIGHT", 8, -8)
    highlight:SetVertexColor(1, 1, 1, 0.6)
    highlight:Hide()
    f.highlight = highlight
    f.slotIndex = i

    -- Tooltip with bonus stats on hover
    f:SetScript("OnEnter", function(self)
        local g = guardians[self.slotIndex]
        if not g or not g.creatureGuid then return end

        GameTooltip:SetOwner(self, "ANCHOR_BOTTOMLEFT")
        GameTooltip:AddLine(g.guardianName ~= "" and g.guardianName or "Guardian", 1, 1, 1)

        local archName = ARCHETYPE_NAMES[g.archetype] or "DPS"
        local archColor = ARCHETYPE_COLORS[g.archetype] or ARCHETYPE_COLORS[0]
        GameTooltip:AddLine(archName, archColor[1], archColor[2], archColor[3])

        -- Bonus stats (WoW-like attributes with stat-appropriate colors)
        local hasBonus = false
        if g.bonusStr and g.bonusStr > 0 then
            GameTooltip:AddLine("+" .. g.bonusStr .. " Strength", 0.8, 0.2, 0.2)
            hasBonus = true
        end
        if g.bonusAgi and g.bonusAgi > 0 then
            GameTooltip:AddLine("+" .. g.bonusAgi .. " Agility", 0.2, 0.8, 0.2)
            hasBonus = true
        end
        if g.bonusInt and g.bonusInt > 0 then
            GameTooltip:AddLine("+" .. g.bonusInt .. " Intellect", 0.2, 0.5, 1)
            hasBonus = true
        end
        if g.bonusSta and g.bonusSta > 0 then
            GameTooltip:AddLine("+" .. g.bonusSta .. " Stamina", 1, 0.8, 0)
            hasBonus = true
        end
        if g.bonusAP and g.bonusAP > 0 then
            GameTooltip:AddLine("+" .. g.bonusAP .. " Attack Power", 0.8, 0.2, 0.2)
            hasBonus = true
        end
        if g.bonusSP and g.bonusSP > 0 then
            GameTooltip:AddLine("+" .. g.bonusSP .. " Spell Power", 0.5, 0.3, 1)
            hasBonus = true
        end
        if g.bonusCritR and g.bonusCritR > 0 then
            GameTooltip:AddLine("+" .. g.bonusCritR .. " Crit Rating", 1, 0.5, 0)
            hasBonus = true
        end
        if g.bonusDodgeR and g.bonusDodgeR > 0 then
            GameTooltip:AddLine("+" .. g.bonusDodgeR .. " Dodge Rating", 0.6, 0.8, 0.6)
            hasBonus = true
        end
        if g.bonusParryR and g.bonusParryR > 0 then
            GameTooltip:AddLine("+" .. g.bonusParryR .. " Parry Rating", 0.6, 0.8, 0.6)
            hasBonus = true
        end
        if g.bonusHasteR and g.bonusHasteR > 0 then
            GameTooltip:AddLine("+" .. g.bonusHasteR .. " Haste Rating", 0.8, 0.8, 0)
            hasBonus = true
        end
        if g.bonusHitR and g.bonusHitR > 0 then
            GameTooltip:AddLine("+" .. g.bonusHitR .. " Hit Rating", 0.8, 0.8, 0)
            hasBonus = true
        end
        if g.bonusBlockR and g.bonusBlockR > 0 then
            GameTooltip:AddLine("+" .. g.bonusBlockR .. " Block Rating", 0.6, 0.8, 1)
            hasBonus = true
        end
        if g.bonusBlockV and g.bonusBlockV > 0 then
            GameTooltip:AddLine("+" .. g.bonusBlockV .. " Block Value", 0.6, 0.8, 1)
            hasBonus = true
        end
        if g.bonusArmor and g.bonusArmor > 0 then
            GameTooltip:AddLine("+" .. g.bonusArmor .. " Armor", 1, 1, 0)
            hasBonus = true
        end
        if g.bonusWeapDmg and g.bonusWeapDmg > 0 then
            GameTooltip:AddLine(string.format("+%.1f Weapon Damage", g.bonusWeapDmg), 1, 0.8, 0)
            hasBonus = true
        end
        if g.bonusResHoly and g.bonusResHoly > 0 then
            GameTooltip:AddLine("+" .. g.bonusResHoly .. " Holy Res", 1, 0.9, 0.5)
            hasBonus = true
        end
        if g.bonusResFire and g.bonusResFire > 0 then
            GameTooltip:AddLine("+" .. g.bonusResFire .. " Fire Res", 1, 0.3, 0)
            hasBonus = true
        end
        if g.bonusResNature and g.bonusResNature > 0 then
            GameTooltip:AddLine("+" .. g.bonusResNature .. " Nature Res", 0, 0.8, 0)
            hasBonus = true
        end
        if g.bonusResFrost and g.bonusResFrost > 0 then
            GameTooltip:AddLine("+" .. g.bonusResFrost .. " Frost Res", 0.2, 0.5, 1)
            hasBonus = true
        end
        if g.bonusResShadow and g.bonusResShadow > 0 then
            GameTooltip:AddLine("+" .. g.bonusResShadow .. " Shadow Res", 0.5, 0, 0.8)
            hasBonus = true
        end
        if g.bonusResArcane and g.bonusResArcane > 0 then
            GameTooltip:AddLine("+" .. g.bonusResArcane .. " Arcane Res", 0.8, 0.6, 1)
            hasBonus = true
        end

        if not hasBonus then
            GameTooltip:AddLine("Drop equipment to feed stats", 0.5, 0.5, 0.5)
        end

        GameTooltip:Show()
    end)
    f:SetScript("OnLeave", function()
        GameTooltip:Hide()
    end)

    -- Item drag-and-drop for feeding: request stat preview from server
    f:SetScript("OnReceiveDrag", function(self)
        local infoType, itemId, itemLink = GetCursorInfo()
        if infoType == "item" then
            local g = guardians[self.slotIndex]
            if not g or not g.hasGuardian then
                ClearCursor()
                return
            end
            -- Store the link for the preview dialog
            feedData.itemLink = itemLink
            feedData.itemEntry = itemId
            -- Request stat preview from server (server validates and sends FEEDPREVIEW)
            SendChatMessage(".capture feedpreview " .. itemId, "SAY")
            ClearCursor()
        end
    end)

    guardianFrames[i] = f
end

local function GetHealthColor(pct)
    if pct > 0.5 then
        return 0.0 + (1.0 - pct) * 2.0, 0.8, 0.0
    else
        return 0.8, pct * 1.6, 0.0
    end
end

-- Guardian frames are secure buttons (left click runs a targeting macro), so
-- Show/Hide/SetAttribute are blocked in combat. Defer those until combat ends.
local secureUpdatePending = false

local function UpdateSecureFrame(f, shown, macrotext)
    if InCombatLockdown() then
        if (f:IsShown() and true or false) ~= shown or f:GetAttribute("macrotext") ~= macrotext then
            secureUpdatePending = true
        end
        return
    end

    f:SetAttribute("macrotext", macrotext)
    if shown then
        f:Show()
    else
        f:Hide()
    end
end

function RefreshGuardianFrames()
    local targetGuid = UnitGUID("target")
    for i = 0, MAX_SLOTS - 1 do
        local g = guardians[i]
        local f = guardianFrames[i]
        if g.creatureGuid then
            local displayName = g.guardianName ~= "" and g.guardianName or "Guardian"

            -- Update name
            f.nameText:SetText(displayName)

            -- Update health bar
            local maxHP = g.maxHP > 0 and g.maxHP or 1
            f.hpBar:SetMinMaxValues(0, maxHP)
            f.hpBar:SetValue(g.curHP)
            local hpPct = g.curHP / maxHP
            f.hpBar:SetStatusBarColor(GetHealthColor(hpPct))
            f.hpText:SetText(math.floor(hpPct * 100 + 0.5) .. "%")

            -- Update power bar
            local maxPow = g.maxPow > 0 and g.maxPow or 1
            f.powBar:SetMinMaxValues(0, maxPow)
            f.powBar:SetValue(g.curPow)
            local powColor = POWER_COLORS[g.powType] or POWER_COLORS[0]
            f.powBar:SetStatusBarColor(powColor[1], powColor[2], powColor[3])

            -- Update portrait: use SetUnit for proper textured headshot
            local unitToken = FindUnitTokenByGuid(g.creatureGuid)
            if unitToken then
                f.portrait:SetUnit(unitToken)
                f.portrait:SetCamera(0)
                f.portrait:Show()
                f.portraitSet = true
            elseif not f.portraitSet then
                f.portrait:Hide()
            end

            -- Archetype border tint
            local archColor = ARCHETYPE_COLORS[g.archetype] or ARCHETYPE_COLORS[0]
            f:SetBackdropBorderColor(archColor[1], archColor[2], archColor[3], 0.9)

            -- Target highlight
            if targetGuid and g.creatureGuid == targetGuid then
                f.highlight:Show()
            else
                f.highlight:Hide()
            end

            UpdateSecureFrame(f, true, "/targetexact " .. displayName)
        else
            f.highlight:Hide()
            f.portraitSet = false
            f.portrait:Hide()
            UpdateSecureFrame(f, false, "")
        end
    end
end

-- ============================================================================
-- Event Handling
-- ============================================================================

local eventFrame = CreateFrame("Frame")
eventFrame:RegisterEvent("CHAT_MSG_ADDON")
eventFrame:RegisterEvent("PLAYER_LOGIN")
eventFrame:RegisterEvent("PLAYER_TARGET_CHANGED")
eventFrame:RegisterEvent("PLAYER_REGEN_ENABLED")

eventFrame:SetScript("OnEvent", function(self, event, arg1, arg2, ...)
    if event == "CHAT_MSG_ADDON" and arg1 == "CCAPTURE" then
        local msg = arg2
        if not msg then return end

        if msg:find("^SPELLS") then
            ParseSpells(msg)
        elseif msg:find("^ARCH") then
            ParseArchetype(msg)
        elseif msg:find("^NAME") then
            ParseName(msg)
        elseif msg:find("^GUID") then
            ParseGuid(msg)
        elseif msg:find("^DISMISS") then
            ParseDismiss(msg)
        elseif msg:find("^CLEAR") then
            ParseClear(msg)
        elseif msg:find("^HPOW") then
            ParseHealthPower(msg)
        elseif msg:find("^ENTRY") then
            ParseEntry(msg)
        elseif msg:find("^BONUS") then
            ParseBonus(msg)
        elseif msg:find("^FEEDPREVIEW") then
            ParseFeedPreview(msg)
        elseif CreatureCapture.OnResonanceMessage then
            CreatureCapture.OnResonanceMessage(msg)
        end

    elseif event == "PLAYER_TARGET_CHANGED" then
        OnTargetChanged()

    elseif event == "PLAYER_REGEN_ENABLED" then
        if secureUpdatePending then
            secureUpdatePending = false
            RefreshGuardianFrames()
        end

    elseif event == "PLAYER_LOGIN" then
        RestorePosition(spellbook, "spellbook")
        for i = 0, MAX_SLOTS - 1 do
            RestorePosition(guardianFrames[i], "guardianFrame" .. i)
        end
    end
end)

-- ============================================================================
-- Slash Command: Toggle spellbook visibility
-- ============================================================================

SLASH_CCAPTURE1 = "/guardian"
SLASH_CCAPTURE2 = "/ccapture"
SlashCmdList["CCAPTURE"] = function(msg)
    if CreatureCapture.HandleSlash and CreatureCapture.HandleSlash(msg) then
        return
    end

    if msg == "chain" and CreatureCapture.PrintChainReadout then
        CreatureCapture.PrintChainReadout()
        return
    end

    if spellbook:IsShown() then
        spellbook:Hide()
    else
        local anyGuardian = false
        for i = 0, MAX_SLOTS - 1 do
            if guardians[i].hasGuardian then
                anyGuardian = true
                break
            end
        end
        if anyGuardian then
            RefreshSpellbook()
            spellbook:Show()
        else
            DEFAULT_CHAT_FRAME:AddMessage("|cff00ff00[Creature Capture]|r No guardians captured.")
        end
    end
end
