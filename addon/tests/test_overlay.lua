-- Runs the addon's Resonance overlay against WoW API stubs (Lua 5.1, like the 3.3.5 client).
-- Usage, from anywhere: lua addon/tests/test_overlay.lua
local here = (arg[0]:match("^(.*)/[^/]*$") or ".") .. "/"
local ADDON = here .. "../CreatureCapture"
dofile(here .. "wowstub.lua")
CreatureCaptureDB = {}
for _, f in ipairs({ "CreatureCapture.lua", "Resonance.lua", "Overlay.lua" }) do
    local chunk = assert(loadfile(ADDON .. "/" .. f))
    chunk()
end
local CC = CreatureCapture
local msg = CC.OnResonanceMessage
local fails = 0
local function check(label, got, want)
    if got ~= want then
        fails = fails + 1
        print("FAIL " .. label .. ": got " .. tostring(got) .. ", want " .. tostring(want))
    else
        print("ok   " .. label)
    end
end

-- A: one tagged mob, matched by name + health
local k1 = MakePlate("Kobold Miner", 900, 1000)
msg("RUNITS:1:1:1:F130000C6B000001/900/1000/-/0=62,1~40/Kobold Miner")
Tick()
check("A icons", Icons(k1), "Spell_Fire_Immolation,Spell_Frost_FrostNova~")

-- B: Signal ready on Burn -> Burn glows, star shows
msg("RUNITS:2:1:1:F130000C6B000001/900/1000/0.0/0=60,1~40/Kobold Miner")
Tick()
check("B glow", Icons(k1), "Spell_Fire_Immolation*,Spell_Frost_FrostNova~ [star]")

-- B2: cooldown spiral keeps its start across updates
local o = Overlay(k1)
local start1 = o.icons[1].cdStart
msg("RUNITS:3:1:1:F130000C6B000001/890/1000/0.0/0=58,1~45/Kobold Miner")
Tick()
check("B2 spiral kept", Overlay(k1).icons[1].cdStart, start1)

-- C: look-alikes at full health with different statuses -> no icons until one is targeted
k1:Hide()
check("C hidden plate clears overlay", Icons(k1), nil)
local a = MakePlate("Kobold Miner", 1000, 1000)
local b = MakePlate("Kobold Miner", 1000, 1000)
msg("RUNITS:4:1:1:F130000C6B00000A/1000/1000/-/0=50/Kobold Miner;F130000C6B00000B/1000/1000/-/2=50/Kobold Miner")
Tick()
check("C ambiguous a", Icons(a), nil)
check("C ambiguous b", Icons(b), nil)
units.target = { guid = "0xF130000C6B00000B", name = "Kobold Miner", hp = 1000, max = 1000 }
a.alpha, b.alpha = 0.5, 1
Tick()
check("C target learned b", Icons(b), "Spell_Nature_Lightning")
check("C other resolved a", Icons(a), "Spell_Fire_Immolation")

-- C2: same statuses on look-alikes -> both shown even without a GUID
units.target = nil
local c = MakePlate("Gnoll", 500, 500)
local d = MakePlate("Gnoll", 500, 500)
msg("RUNITS:5:1:1:F130000C6B0000C1/500/500/-/3~20/Gnoll;F130000C6B0000C2/500/500/-/3~20/Gnoll")
Tick()
check("C2 twin c", Icons(c), "Ability_Creature_Poison_06~")
check("C2 twin d", Icons(d), "Ability_Creature_Poison_06~")

-- D: mouseover learning
for _, p in ipairs({ a, b, c, d }) do p:Hide() end
local e = MakePlate("Murloc", 300, 300)
local f = MakePlate("Murloc", 300, 300)
units.mouseover = { guid = "0xF130000C6B0000E2", name = "Murloc", hp = 300, max = 300 }
f.hl.shown = true
msg("RUNITS:6:1:1:F130000C6B0000E1/300/300/-/9=20/Murloc;F130000C6B0000E2/300/300/-/10=20/Murloc")
Tick()
check("D mouseover f", Icons(f), "Spell_Nature_StrangleVines")
check("D other e", Icons(e), "Spell_Frost_Stun")
units.mouseover = nil
f.hl.shown = false

-- E: chunked message, applied only when complete
msg("RUNITS:7:1:2:F130000C6B0000E1/300/300/0.e/0=20,1=20,9=20/Murloc")
Tick()
check("E partial keeps old", Icons(e), "Spell_Frost_Stun")
msg("RUNITS:7:2:2:F130000C6B0000E2/300/300/-/10=20/Murloc")
Tick()
check("E any-element glow", Icons(e), "Spell_Fire_Immolation*,Spell_Frost_FrostNova*,Spell_Frost_Stun [star]")

-- F: Signal pop-up over the ready unit's plate
msg("SIGNAL:0:Prismatic:3.2:1")
local popupShown = e.children and false
for _, ch in ipairs(e.children) do
    if ch.text and ch.shown and ch.text.text and ch.text.text:find("Prismatic") then popupShown = true end
end
check("F popup on plate", popupShown, true)

-- G: /guardian plates off hides, on restores
SlashCmdList["CCAPTURE"]("plates off")
check("G off", Icons(e), nil)
SlashCmdList["CCAPTURE"]("plates on")
check("G on", Icons(e) ~= nil, true)

-- H: empty list clears everything
msg("RUNITS:8:1:1:")
Tick()
check("H cleared", Icons(e), nil)

-- I: team row under the lowest shown guardian frame, Ward glows for a ready Bulwark
CC.guardianFrames[1]:Show()
msg("RSTATE:0:0:1:Bulwark:1=40,2~30::1=Bulwark:Kobold")
local row = CaptureResonanceTeamRow
check("I row shown", row.shown, true)
local ward = row.children[2]
check("I ward glow", ward.glow.shown, true)
check("I fervor building alpha", row.children[3].alpha, 0.7)
check("I recovery inactive alpha", row.children[1].alpha, 0.3)

-- J: nameplates off hint after 5s of units with no plate shown
for _, p in ipairs({ e, f }) do p:Hide() end
msg("RUNITS:9:1:1:F130000C6B0000E1/300/300/-/9=20/Murloc")
for _ = 1, 30 do Tick() end
check("J hint", #chat >= 1 and chat[#chat]:find("nameplates") ~= nil, true)

-- K: Signal buttons beside the guardian frames, several ready at once
local sent = {}
SendChatMessage = function(text) table.insert(sent, text) end
GetSpellInfo = function(id) return "Spell" .. id, "", "Interface\\Icons\\Spell" .. id end
CC.guardians[0].creatureGuid = "0xF1500000000000A0"
CC.guardians[2].creatureGuid = "0xF1500000000000A2"
CC.guardians[3].creatureGuid = "0xF1500000000000A3"
msg("RSLOT:0:133:0:0:0:0:0:0:0:3")
msg("RSLOT:2:585:0:0:0:0:0:0:0:1")
msg("RSLOT:3:0:0:0:0:0:0:0:0:0")
msg("RSTATE:1:80:0:Shatter:::0=Shatter,2=Nova:Kobold")
local b0, b2, b3 = CaptureGuardianSignalButton0, CaptureGuardianSignalButton2, CaptureGuardianSignalButton3
check("K b0 ready", b0.shown and b0.glow.shown and b0.label.text, "Shatter")
check("K b2 ready too", b2.shown and b2.glow.shown and b2.label.text, "Nova")
check("K b3 no Signal hidden", b3.shown, false)
check("K frame glows both", CC.guardianFrames[0].signalGlow.shown and CC.guardianFrames[2].signalGlow.shown, true)
b2.scripts.OnClick(b2)
check("K click fires guardian 3", sent[#sent], ".capture fire 3")
msg("SIGNAL:2:Nova:2.88:2")
check("K fired one stops glowing", b2.glow.shown, false)
check("K other still ready", b0.glow.shown, true)
msg("RSTATE:2:100:-1::::0=Shatter:Kobold")
check("K b2 dim after RSTATE", b2.alpha, 0.6)
CreatureCapture_FireGuardianSignal(1)
check("K keybind", sent[#sent], ".capture fire 1")

-- L: Signal guide shows only the hovered Signal's reactions, and who sets each up
local lines = {}
GameTooltip.AddLine = function(_, t) table.insert(lines, t) end
GameTooltip.AddDoubleLine = function(_, l, r) table.insert(lines, l .. " | " .. r) end
local function guideText(slot, shift)
    lines = {}
    IsShiftKeyDown = function() return shift end
    CC.ShowSignalGuide(UIParent, slot)
    return table.concat(lines, "\n")
end
CC.guardians[0].guardianName = "Wolf"
CC.guardians[2].guardianName = "Imp"
-- Wolf: Holy Signal (kinds bit 6 = 64), its spells apply Burn (bit 0); Imp applies Stagger (bit 9 = 512)
msg("RSLOT:0:133:1:0:0:0:0:0:0:3:64")
msg("RSLOT:2:585:512:0:0:0:0:0:0:1:2")
local g = guideText(0, false)
check("L holy rows only", g:find("Exorcised") ~= nil and g:find("Penance") ~= nil and g:find("Shatter") == nil, true)
check("L burn set up by itself", g:find("set up by Wolf %(itself%)") ~= nil, true)
check("L stagger set up by Imp", g:find("set up by Imp") ~= nil, true)
check("L blight nobody", g:find("none of your guardians") ~= nil, true)
check("L sources filtered", g:find("knockbacks") == nil and g:find("stuns") ~= nil, true)
local all = guideText(0, true)
check("L shift shows all", all:find("Shatter") ~= nil and all:find("set up by") == nil, true)
-- Imp: Fire Signal (kinds 2) with no RSLOT kinds from an old server -> everything
msg("RSLOT:3:585:0:0:0:0:0:0:0:1")
check("L unknown kinds shows all", guideText(3, false):find("Shatter") ~= nil, true)

print(fails == 0 and "ALL PASSED" or (fails .. " FAILED"))
os.exit(fails == 0 and 0 or 1)
