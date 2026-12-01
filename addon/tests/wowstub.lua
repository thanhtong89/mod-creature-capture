-- Minimal WoW 3.3.5 API stubs: enough to load the addon and drive Overlay.lua.
local noop = function() end
frames = {}

local Obj = {}
Obj.__index = function(t, k)
    local m = rawget(Obj, k)
    if m then return m end
    if k:find("^%u") then return noop end -- API methods are capitalised; data fields stay nil
end

local function new(kind, name, parent)
    local o = setmetatable({ kind = kind, name = name, parent = parent, shown = true, alpha = 1,
        scripts = {}, regions = {}, children = {}, attrs = {} }, Obj)
    if parent and parent.children and kind ~= "Texture" and kind ~= "FontString" then
        table.insert(parent.children, o)
    elseif parent and parent.regions then
        table.insert(parent.regions, o)
    end
    return o
end

function Obj:GetObjectType() return self.kind end
function Obj:GetName() return self.name end
function Obj:Show() self.shown = true; if self.scripts.OnShow then self.scripts.OnShow(self) end end
function Obj:Hide() local was = self.shown; self.shown = false; if was and self.scripts.OnHide then self.scripts.OnHide(self) end end
function Obj:IsShown() return self.shown end
function Obj:IsVisible()
    local o = self
    while o do if not o.shown then return false end; o = o.parent end
    return true
end
function Obj:SetAlpha(a) self.alpha = a end
function Obj:GetAlpha() return self.alpha end
function Obj:SetScript(k, f) self.scripts[k] = f end
function Obj:GetScript(k) return self.scripts[k] end
function Obj:HookScript(k, f)
    local old = self.scripts[k]
    self.scripts[k] = old and function(...) old(...); f(...) end or f
end
function Obj:CreateTexture(name) return new("Texture", name, self) end
function Obj:CreateFontString(name) return new("FontString", name, self) end
function Obj:SetTexture(p, ...) self.texture = p; return 1 end
function Obj:GetTexture() return type(self.texture) == "string" and self.texture or nil end
function Obj:SetText(t) self.text = t end
function Obj:GetText() return self.text end
function Obj:GetRegions() return unpack(self.regions) end
function Obj:GetChildren() return unpack(self.children) end
function Obj:GetNumChildren() return #self.children end
function Obj:SetMinMaxValues(a, b) self.min, self.max = a, b end
function Obj:GetMinMaxValues() return self.min or 0, self.max or 1 end
function Obj:SetValue(v) self.value = v end
function Obj:GetValue() return self.value or 0 end
function Obj:GetFrameLevel() return 1 end
function Obj:SetDesaturated(d) self.desat = d; return 1 end
function Obj:SetCooldown(s, d) self.cdStart, self.cdDur = s, d end
function Obj:SetAttribute(k, v) self.attrs[k] = v end
function Obj:GetAttribute(k) return self.attrs[k] end
function Obj:GetPoint() return "CENTER", nil, "CENTER", 0, 0 end
function Obj:GetWidth() return 100 end
function Obj:GetHeight() return 20 end

function CreateFrame(kind, name, parent)
    local f = new(kind, name, parent)
    if name then _G[name] = f end
    table.insert(frames, f)
    return f
end

UIParent = new("Frame", "UIParent")
WorldFrame = new("Frame", "WorldFrame")
MinimapCluster = new("Frame", "MinimapCluster")
GameTooltip = new("GameTooltip", "GameTooltip")
chat = {}
DEFAULT_CHAT_FRAME = { AddMessage = function(_, m) table.insert(chat, m) end }

now = 100
function GetTime() return now end
function InCombatLockdown() return false end
function strtrim(s) return (s:gsub("^%s+", ""):gsub("%s+$", "")) end
function strsplit(d, s, limit)
    local out, pos, n = {}, 1, 0
    while true do
        n = n + 1
        if limit and n == limit then table.insert(out, s:sub(pos)); break end
        local a, b = s:find(d, pos, true)
        if not a then table.insert(out, s:sub(pos)); break end
        table.insert(out, s:sub(pos, a - 1)); pos = b + 1
    end
    return unpack(out)
end
bit = {
    band = function(a, b) local r, p = 0, 1; while a > 0 and b > 0 do if a % 2 == 1 and b % 2 == 1 then r = r + p end; a, b, p = math.floor(a / 2), math.floor(b / 2), p * 2 end; return r end,
    lshift = function(a, n) return a * 2 ^ n end,
    bor = function(a, b) local r, p = 0, 1; while a > 0 or b > 0 do if a % 2 == 1 or b % 2 == 1 then r = r + p end; a, b, p = math.floor(a / 2), math.floor(b / 2), p * 2 end; return r end,
}

-- Units: units["target"] = { guid, name, hp, max, friend }
units = {}
function UnitExists(u) return units[u] ~= nil end
function UnitGUID(u) return units[u] and units[u].guid end
function UnitName(u) return units[u] and units[u].name end
function UnitHealth(u) return units[u] and units[u].hp or 0 end
function UnitHealthMax(u) return units[u] and units[u].max or 0 end
function UnitIsFriend(_, u) return units[u] and units[u].friend or false end

SlashCmdList = {}
StaticPopupDialogs = {}

-- Any other API global: a no-op function
setmetatable(_G, { __index = function(_, k) if k:find("^CreatureCapture") then return nil end; return noop end })

-- Test helpers
function MakePlate(name, hp, max)
    local p = new("Frame", nil, WorldFrame)
    p:CreateTexture():SetTexture("Interface\\TargetingFrame\\UI-TargetingFrame-Flash")
    p:CreateTexture():SetTexture("Interface\\Tooltips\\Nameplate-Border")
    local hl = p:CreateTexture(); hl:SetTexture("Interface\\Tooltips\\Nameplate-Glow"); hl.shown = false
    p.hl = hl
    p.nameFs = p:CreateFontString(); p.nameFs:SetText(name)
    p:CreateFontString():SetText("80")
    p.health = new("StatusBar", nil, p); p.health:SetMinMaxValues(0, max); p.health:SetValue(hp)
    p.castbar = new("StatusBar", nil, p)
    return p
end

function Tick(dt)
    now = now + (dt or 0.25)
    for _, f in ipairs(frames) do
        if f.scripts.OnUpdate then f.scripts.OnUpdate(f, dt or 0.25) end
    end
end

function Overlay(p)
    for _, c in ipairs(p.children) do
        if c.kind == "Frame" and c.icons then return c end
    end
end

function Icons(p)
    local o = Overlay(p)
    if not o or not o.shown then return nil end
    local out = {}
    for _, i in ipairs(o.icons) do
        if i.shown then table.insert(out, i.iconName .. (i.glow.shown and "*" or "") .. (i.cd.shown and "" or "~")) end
    end
    return table.concat(out, ",") .. (o.star.shown and " [star]" or "")
end
