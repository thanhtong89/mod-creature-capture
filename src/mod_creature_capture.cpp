/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 *
 * Creature Capture Module
 * Allows players to capture NPCs and turn them into guardian companions.
 * Supports up to 4 guardian slots per player with archetype system (Tank/DPS/Healer).
 */

#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "CreatureCapture.h"
#include "DatabaseEnv.h"
#include "DataMap.h"
#include "DBCStores.h"
#include "ItemScript.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "Resonance.h"
#include "ScriptedGossip.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellMgr.h"
#include "SpellScript.h"
#include "SpellScriptLoader.h"
#include "TemporarySummon.h"
#include "Unit.h"
#include "WorldPacket.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

// Tesseract item constant (uses existing item 44807 from client Item.dbc)
constexpr uint32 ITEM_TESSERACT = 44807;

// Addon message prefix
static constexpr char ADDON_PREFIX[] = "CCAPTURE";

// Limits
constexpr uint32 MAX_GUARDIAN_SLOTS  = 4;
constexpr uint32 MAX_GUARDIAN_SPELLS = 8;

// Follow distance
constexpr float GUARDIAN_FOLLOW_DIST = 3.0f;

// Follow angles per slot (spread around player)
// Slot 0: front-right (~45deg), Slot 1: back-right (~135deg),
// Slot 2: back-left (~225deg), Slot 3: front-left (~315deg)
static const float GUARDIAN_FOLLOW_ANGLES[MAX_GUARDIAN_SLOTS] = {
    static_cast<float>(M_PI / 4.0),          // 45
    static_cast<float>(3.0 * M_PI / 4.0),    // 135
    static_cast<float>(5.0 * M_PI / 4.0),    // 225
    static_cast<float>(7.0 * M_PI / 4.0),    // 315
};

// Gossip action encoding for Tesseract item:
//   encoded = slot * 10 + action   (actions 1-6)
//   decode:  slot = encoded / 10,  action = encoded % 10
enum TesseractGossipActions
{
    TESSERACT_ACTION_SUMMON          = 1,
    TESSERACT_ACTION_DISMISS         = 2,
    TESSERACT_ACTION_INFO            = 3,
    TESSERACT_ACTION_RELEASE         = 4,  // shows confirm sub-menu
    TESSERACT_ACTION_RELEASE_PRESERVE = 5, // release + keep spells/stats for next occupant
    TESSERACT_ACTION_RELEASE_WIPE    = 6,  // release + erase everything
    TESSERACT_ACTION_SUMMON_ALL      = 97,
    TESSERACT_ACTION_DISMISS_ALL     = 98,
    TESSERACT_ACTION_CLOSE           = 99
};

// Guardian gossip action encoding:
//   encoded = 100 + slot * 10 + subAction
//   subAction 0-2 = archetype (DPS/Tank/Healer)
//   subAction 3-6 = resource type (3=mana, 4=rage, 5=focus, 6=energy)
//   decode:  slot = (encoded - 100) / 10, subAction = (encoded - 100) % 10
enum GuardianGossipActions
{
    GUARDIAN_ACTION_BASE            = 100,
    GUARDIAN_RESOURCE_OFFSET        = 3,   // resource subAction = 3 + powerType
    GUARDIAN_DPS_MELEE              = 7,   // subAction for melee DPS stance
    GUARDIAN_DPS_RANGED             = 8,   // subAction for ranged DPS stance
    GUARDIAN_ACTION_DISMISS         = 198,
    GUARDIAN_ACTION_CLOSE           = 199
};

// Guardian archetypes
enum GuardianArchetype : uint8
{
    ARCHETYPE_DPS    = 0,
    ARCHETYPE_TANK   = 1,
    ARCHETYPE_HEALER = 2
};

static const char* ArchetypeName(uint8 arch)
{
    switch (arch)
    {
        case ARCHETYPE_TANK:   return "Tank";
        case ARCHETYPE_HEALER: return "Healer";
        default:               return "DPS";
    }
}

static const char* PowerTypeName(uint8 powerType)
{
    switch (powerType)
    {
        case POWER_MANA:   return "Mana";
        case POWER_RAGE:   return "Rage";
        case POWER_FOCUS:  return "Focus";
        case POWER_ENERGY: return "Energy";
        default:           return "Mana";
    }
}

static uint32 CalculateMaxPower(Powers powerType, uint8 level)
{
    switch (powerType)
    {
        case POWER_MANA:   return 800 + level * 60;   // ~800 at L1, ~5600 at L80
        case POWER_RAGE:   return 1000;                // Always 1000 (displays as 100)
        case POWER_FOCUS:  return 100;                 // Always 100
        case POWER_ENERGY: return 100;                 // Always 100
        default:           return 1000;
    }
}

// Base mana used for ManaCostPercentage calculation (mirrors player base mana).
// Kept lower than MaxPower so percentage-based spell costs stay reasonable.
static uint32 CalculateBaseMana(uint8 level)
{
    return 200 + level * 15;  // ~200 at L1, ~1400 at L80
}

// Cost in copper for switching guardian resource type (1.07^level gold)
static uint32 CalculateResourceSwitchCost(uint8 level)
{
    double cost = std::pow(1.07, static_cast<double>(level));
    return static_cast<uint32>(cost * 10000); // gold to copper
}

// Formats a copper amount as "Xg Ys Zc", omitting zero parts ("0c" if all are zero).
static std::string FormatMoney(uint32 copper)
{
    std::string out;
    if (uint32 gold = copper / 10000)
        out += std::to_string(gold) + "g";
    if (uint32 silver = (copper % 10000) / 100)
        out += (out.empty() ? "" : " ") + std::to_string(silver) + "s";
    if (uint32 rest = copper % 100)
        out += (out.empty() ? "" : " ") + std::to_string(rest) + "c";
    return out.empty() ? "0c" : out;
}

// ============================================================================
// Module Configuration (before data structures so FindEmptySlot can use it)
// ============================================================================

struct CreatureCaptureConfig
{
    bool enabled = true;
    bool announce = true;
    uint32 guardianDuration = 0;
    bool allowElite = false;
    bool allowBoss  = true;
    bool allowRare  = true;
    int32 maxLevelDiff = 5;
    uint8 minCreatureLevel = 1;
    uint32 healthPct = 100;
    uint32 damagePct = 100;
    uint8 maxSlots = 4;
    uint32 leechChance = 10;
    uint32 leechPct = 2;

    void Load()
    {
        enabled = sConfigMgr->GetOption<bool>("CreatureCapture.Enable", true);
        announce = sConfigMgr->GetOption<bool>("CreatureCapture.Announce", true);
        guardianDuration = sConfigMgr->GetOption<uint32>("CreatureCapture.GuardianDuration", 0);
        allowElite = sConfigMgr->GetOption<bool>("CreatureCapture.AllowElite", false);
        allowBoss  = sConfigMgr->GetOption<bool>("CreatureCapture.AllowBoss",  true);
        allowRare  = sConfigMgr->GetOption<bool>("CreatureCapture.AllowRare",  true);
        maxLevelDiff = sConfigMgr->GetOption<int32>("CreatureCapture.MaxLevelDiff", 5);
        minCreatureLevel = sConfigMgr->GetOption<uint8>("CreatureCapture.MinCreatureLevel", 1);
        healthPct = sConfigMgr->GetOption<uint32>("CreatureCapture.HealthPct", 100);
        damagePct = sConfigMgr->GetOption<uint32>("CreatureCapture.DamagePct", 100);
        uint8 slots = sConfigMgr->GetOption<uint8>("CreatureCapture.MaxSlots", 4);
        maxSlots = std::max(uint8(1), std::min(uint8(MAX_GUARDIAN_SLOTS), slots));
        leechChance = sConfigMgr->GetOption<uint32>("CreatureCapture.LeechChance", 10);
        leechPct = sConfigMgr->GetOption<uint32>("CreatureCapture.LeechPct", 2);
    }
};

static CreatureCaptureConfig config;

// ============================================================================
// Addon Message Helpers (slot-aware)
// ============================================================================

static void SendCaptureAddonMessage(Player* player, std::string const& msg)
{
    WorldPacket data;
    std::size_t len = msg.length();
    data.Initialize(SMSG_MESSAGECHAT, 1 + 4 + 8 + 4 + 8 + 4 + 1 + len + 1);
    data << uint8(CHAT_MSG_WHISPER);
    data << uint32(LANG_ADDON);
    data << uint64(0);
    data << uint32(0);
    data << uint64(0);
    data << uint32(len + 1);
    data << msg;
    data << uint8(0);
    player->GetSession()->SendPacket(&data);
}

static void SendGuardianSpells(Player* player, uint8 slot, uint32 const* spells)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tSPELLS:" << (uint32)slot;
    for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        ss << ":" << spells[i];
    SendCaptureAddonMessage(player, ss.str());
}

static void SendGuardianArchetype(Player* player, uint8 slot, uint8 archetype)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tARCH:" << (uint32)slot << ":" << (uint32)archetype;
    SendCaptureAddonMessage(player, ss.str());
}

static void SendGuardianName(Player* player, uint8 slot, std::string const& name)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tNAME:" << (uint32)slot << ":" << name;
    SendCaptureAddonMessage(player, ss.str());
}

static void SendGuardianDismiss(Player* player, uint8 slot)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tDISMISS:" << (uint32)slot;
    SendCaptureAddonMessage(player, ss.str());
}

static void SendGuardianGuid(Player* player, uint8 slot, ObjectGuid guid)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tGUID:" << (uint32)slot << ":";
    // Format as hex matching UnitGUID("target") format: 0x0000000000000000
    ss << "0x" << std::hex << std::uppercase << std::setfill('0')
       << std::setw(16) << guid.GetRawValue();
    SendCaptureAddonMessage(player, ss.str());
}

static void SendGuardianPower(Player* player, uint8 slot, uint8 powerType)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tPOWER:" << (uint32)slot << ":" << (uint32)powerType;
    SendCaptureAddonMessage(player, ss.str());
}

static void SendGuardianClear(Player* player, uint8 slot)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tCLEAR:" << (uint32)slot;
    SendCaptureAddonMessage(player, ss.str());
}

static void SendGuardianHealthPower(Player* player, uint8 slot, uint32 curHP, uint32 maxHP, uint32 curPow, uint32 maxPow, uint8 powType)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tHPOW:" << (uint32)slot
       << ":" << curHP << ":" << maxHP
       << ":" << curPow << ":" << maxPow
       << ":" << (uint32)powType;
    SendCaptureAddonMessage(player, ss.str());
}

static void SendGuardianEntry(Player* player, uint8 slot, uint32 creatureEntry)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tENTRY:" << (uint32)slot << ":" << creatureEntry;
    SendCaptureAddonMessage(player, ss.str());
}

// Forward declarations for data types
struct GuardianSlotData;
class CapturedGuardianData;

static void SendGuardianBonuses(Player* player, uint8 slot, GuardianSlotData const& s);
static void SendFullSlotState(Player* player, uint8 slot, GuardianSlotData const& slotData);
static void SendAllSlotsState(Player* player);
static void SendGuardianResonance(Player* player, uint8 slot, GuardianSlotData const& slotData);

// ============================================================================
// Data Structures
// ============================================================================

struct GuardianSlotData
{
    ObjectGuid guardianGuid;
    uint32 guardianEntry    = 0;
    uint8  guardianLevel    = 0;
    uint32 guardianHealth   = 0;
    uint32 guardianPower    = 0;
    uint8  guardianPowerType = 0;
    uint8  archetype        = ARCHETYPE_DPS;
    uint32 spellSlots[MAX_GUARDIAN_SPELLS] = {};
    uint8  signalSlot       = GUARDIAN_NO_SIGNAL_SLOT; // spell slot fired as the resonance Signal
    uint32 displayId        = 0;
    int8   equipmentId      = 0;
    bool   powerChosen      = false;
    bool   rangedDps        = false;
    bool   dismissed        = false;
    bool   savedToDb        = false;

    // Bonus stats (leeched from kills + fed from items)
    // Primary stats
    int32  bonusStrength    = 0;
    int32  bonusAgility     = 0;
    int32  bonusIntellect   = 0;
    int32  bonusStamina     = 0;
    // Secondary ratings
    int32  bonusAttackPower = 0;
    int32  bonusSpellPower  = 0;
    int32  bonusCritRating  = 0;
    int32  bonusDodgeRating = 0;
    int32  bonusParryRating = 0;
    int32  bonusHasteRating = 0;
    int32  bonusHitRating   = 0;
    int32  bonusArmorPenRating  = 0;
    int32  bonusExpertiseRating = 0;
    int32  bonusBlockRating = 0;
    int32  bonusBlockValue  = 0;
    // Flat
    uint32 bonusArmor       = 0;
    float  bonusWeaponDmg   = 0.0f;
    // Resistances
    int32  bonusResHoly     = 0;
    int32  bonusResFire     = 0;
    int32  bonusResNature   = 0;
    int32  bonusResFrost    = 0;
    int32  bonusResShadow   = 0;
    int32  bonusResArcane   = 0;

    void Clear()
    {
        guardianGuid.Clear();
        guardianEntry = 0;
        guardianLevel = 0;
        guardianHealth = 0;
        guardianPower = 0;
        guardianPowerType = 0;
        archetype = ARCHETYPE_DPS;
        memset(spellSlots, 0, sizeof(spellSlots));
        signalSlot = GUARDIAN_NO_SIGNAL_SLOT;
        displayId = 0;
        equipmentId = 0;
        powerChosen = false;
        rangedDps = false;
        dismissed = false;
        savedToDb = false;
        bonusStrength = 0;
        bonusAgility = 0;
        bonusIntellect = 0;
        bonusStamina = 0;
        bonusAttackPower = 0;
        bonusSpellPower = 0;
        bonusCritRating = 0;
        bonusDodgeRating = 0;
        bonusParryRating = 0;
        bonusHasteRating = 0;
        bonusHitRating = 0;
        bonusArmorPenRating = 0;
        bonusExpertiseRating = 0;
        bonusBlockRating = 0;
        bonusBlockValue = 0;
        bonusArmor = 0;
        bonusWeaponDmg = 0.0f;
        bonusResHoly = 0;
        bonusResFire = 0;
        bonusResNature = 0;
        bonusResFrost = 0;
        bonusResShadow = 0;
        bonusResArcane = 0;
    }

    // Clears the creature identity and resets archetype, but preserves accumulated
    // spells and bonus stats so the next guardian captured here inherits them.
    void ClearCreature()
    {
        guardianGuid.Clear();
        guardianEntry = 0;
        guardianLevel = 0;
        guardianHealth = 0;
        guardianPower = 0;
        guardianPowerType = 0;
        archetype = ARCHETYPE_DPS;
        displayId = 0;
        equipmentId = 0;
        powerChosen = false;
        rangedDps = false;
        dismissed = false;
        savedToDb = false;
        // spellSlots, signalSlot and all bonus stats intentionally preserved
    }

    bool HasPreservedProgress() const
    {
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
            if (spellSlots[i] != 0)
                return true;
        return bonusStrength != 0 || bonusAgility != 0 || bonusIntellect != 0 || bonusStamina != 0
            || bonusAttackPower != 0 || bonusSpellPower != 0 || bonusCritRating != 0
            || bonusDodgeRating != 0 || bonusParryRating != 0 || bonusHasteRating != 0
            || bonusHitRating != 0 || bonusArmorPenRating != 0 || bonusExpertiseRating != 0
            || bonusBlockRating != 0 || bonusBlockValue != 0
            || bonusArmor != 0 || bonusWeaponDmg != 0.0f
            || bonusResHoly != 0 || bonusResFire != 0 || bonusResNature != 0
            || bonusResFrost != 0 || bonusResShadow != 0 || bonusResArcane != 0;
    }

    // Sum of all accumulated bonus stat points, regardless of stat type.
    uint32 TotalBonusPoints() const
    {
        int64 total = int64(bonusStrength) + bonusAgility + bonusIntellect + bonusStamina
            + bonusAttackPower + bonusSpellPower + bonusCritRating + bonusDodgeRating
            + bonusParryRating + bonusHasteRating + bonusHitRating + bonusArmorPenRating
            + bonusExpertiseRating + bonusBlockRating + bonusBlockValue
            + bonusArmor + int64(std::lround(bonusWeaponDmg))
            + bonusResHoly + bonusResFire + bonusResNature + bonusResFrost + bonusResShadow + bonusResArcane;
        return total > 0 ? static_cast<uint32>(std::min<int64>(total, std::numeric_limits<uint32>::max())) : 0;
    }

    bool IsOccupied() const { return guardianEntry != 0; }
    bool IsActive()   const { return !guardianGuid.IsEmpty(); }
};

// Cost in copper to preserve a slot's progress on release: 1 silver per accumulated bonus stat point.
static uint32 CalculatePreserveCost(GuardianSlotData const& slot)
{
    constexpr uint32 COPPER_PER_POINT = 100;
    uint64 cost = uint64(slot.TotalBonusPoints()) * COPPER_PER_POINT;
    return static_cast<uint32>(std::min<uint64>(cost, MAX_MONEY_AMOUNT));
}

class CapturedGuardianData : public DataMap::Base
{
public:
    GuardianSlotData slots[MAX_GUARDIAN_SLOTS];

    ObjectGuid pendingCaptureTarget;
    uint8      pendingCaptureSlot = 0;

    int8 FindEmptySlot() const
    {
        for (uint8 i = 0; i < config.maxSlots; ++i)
            if (!slots[i].IsOccupied())
                return static_cast<int8>(i);
        return -1;
    }

    int8 FindSlotByGuid(ObjectGuid guid) const
    {
        if (guid.IsEmpty()) return -1;
        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
            if (slots[i].guardianGuid == guid)
                return static_cast<int8>(i);
        return -1;
    }

    int8 FindSlotByEntry(uint32 entry) const
    {
        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
            if (slots[i].guardianEntry == entry)
                return static_cast<int8>(i);
        return -1;
    }
};

// ============================================================================
// Derived Stat Helpers — convert raw stat accumulators into combat values
// ============================================================================

// Rating conversion constants (level 80, WotLK 3.3.5)
static constexpr float CRIT_RATING_PER_PCT   = 45.91f;
static constexpr float DODGE_RATING_PER_PCT   = 39.35f;
static constexpr float PARRY_RATING_PER_PCT   = 49.18f;
static constexpr float HASTE_RATING_PER_PCT   = 32.79f;
static constexpr float BLOCK_RATING_PER_PCT   = 16.39f;

static float GetBonusMeleeAP(GuardianSlotData const& s)
{
    return static_cast<float>(s.bonusStrength * 2 + s.bonusAttackPower);
}

static float GetBonusRangedAP(GuardianSlotData const& s)
{
    return static_cast<float>(s.bonusAgility + s.bonusAttackPower);
}

static float GetBonusSpellPower(GuardianSlotData const& s)
{
    return static_cast<float>(s.bonusIntellect + s.bonusSpellPower);
}

static uint32 GetBonusHealth(GuardianSlotData const& s)
{
    return static_cast<uint32>(s.bonusStamina * 10);
}

static uint32 GetBonusMana(GuardianSlotData const& s)
{
    return static_cast<uint32>(s.bonusIntellect * 15);
}

static float GetBonusCritPct(GuardianSlotData const& s)
{
    return static_cast<float>(s.bonusAgility) / 62.5f +
           static_cast<float>(s.bonusCritRating) / CRIT_RATING_PER_PCT;
}

static float GetBonusDodgePct(GuardianSlotData const& s)
{
    return static_cast<float>(s.bonusDodgeRating) / DODGE_RATING_PER_PCT;
}

static float GetBonusParryPct(GuardianSlotData const& s)
{
    return static_cast<float>(s.bonusParryRating) / PARRY_RATING_PER_PCT;
}

static float GetBonusHastePct(GuardianSlotData const& s)
{
    return static_cast<float>(s.bonusHasteRating) / HASTE_RATING_PER_PCT;
}

static float GetBonusBlockPct(GuardianSlotData const& s)
{
    return static_cast<float>(s.bonusBlockRating) / BLOCK_RATING_PER_PCT;
}

// bonusBlockValue is tracked for display and DB persistence.
// Creature's native GetShieldBlockValue() = level/2 + str/20;
// bonusStrength flows into that formula naturally.
// bonusBlockValue (from shield Block field) is not injectable without
// a core patch, but is shown in .capture info and the addon tooltip.

// Forward declarations for functions used by CapturedGuardianAI
static void SaveGuardianSlotToDb(Player* player, GuardianSlotData* slotData, uint8 slotIndex);
static void TryLeechFromKill(Player* owner, Creature* killed);

// ============================================================================
// CapturedGuardianAI — Archetype-driven combat AI
// ============================================================================

class CapturedGuardianAI : public CreatureAI
{
public:
    explicit CapturedGuardianAI(Creature* creature, uint8 archetype, uint32 const* spells, uint8 slotIndex, bool rangedDps = false)
        : CreatureAI(creature),
        _owner(nullptr),
        _archetype(archetype),
        _slotIndex(slotIndex),
        _rangedDps(rangedDps),
        _preferredRange(0.0f),
        _recoveryRange(0.0f),
        _updateTimer(1000),
        _combatCheckTimer(500),
        _regenTimer(2000)
    {
        if (spells)
            memcpy(_spellSlots, spells, sizeof(_spellSlots));
        else
            memset(_spellSlots, 0, sizeof(_spellSlots));

        // Detect if any taught spell is a taunt
        _hasTauntSpell = false;
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            if (_spellSlots[i])
            {
                SpellInfo const* si = sSpellMgr->GetSpellInfo(_spellSlots[i]);
                if (si && si->HasAura(SPELL_AURA_MOD_TAUNT))
                {
                    _hasTauntSpell = true;
                    break;
                }
            }
        }

        RecalcPreferredRange();

        // Equip fallback weapons for any spells that need them (e.g. Shoot needs a bow)
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
            if (_spellSlots[i])
                EquipFallbackWeaponForSpell(_spellSlots[i]);

        if (ObjectGuid ownerGuid = me->GetOwnerGUID())
            _owner = ObjectAccessor::GetPlayer(*me, ownerGuid);
    }

    float GetFollowDist() const
    {
        return GUARDIAN_FOLLOW_DIST;
    }

    float GetFollowAngle() const
    {
        return GUARDIAN_FOLLOW_ANGLES[_slotIndex % MAX_GUARDIAN_SLOTS];
    }

    void SetArchetype(uint8 arch)
    {
        _archetype = arch;
        RecalcPreferredRange();
        if (_owner && !me->GetVictim())
        {
            me->GetMotionMaster()->Clear();
            me->GetMotionMaster()->MoveFollow(_owner, GetFollowDist(), GetFollowAngle());
        }
    }

    uint8 GetArchetype() const { return _archetype; }
    uint8 GetSlotIndex() const { return _slotIndex; }
    bool  IsRangedDps()  const { return _rangedDps; }

    void SetRangedDps(bool ranged)
    {
        _rangedDps = ranged;
        RecalcPreferredRange();
        if (_owner && !me->GetVictim())
        {
            me->GetMotionMaster()->Clear();
            me->GetMotionMaster()->MoveFollow(_owner, GetFollowDist(), GetFollowAngle());
        }
    }

    void SetSpell(uint32 slot, uint32 spellId)
    {
        if (slot < MAX_GUARDIAN_SPELLS)
            _spellSlots[slot] = spellId;

        if (spellId)
            EquipFallbackWeaponForSpell(spellId);

        // Re-scan for taunt spells
        _hasTauntSpell = false;
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            if (_spellSlots[i])
            {
                SpellInfo const* si = sSpellMgr->GetSpellInfo(_spellSlots[i]);
                if (si && si->HasAura(SPELL_AURA_MOD_TAUNT))
                {
                    _hasTauntSpell = true;
                    break;
                }
            }
        }

        RecalcPreferredRange();
    }

    uint32 GetSpell(uint32 slot) const
    {
        return (slot < MAX_GUARDIAN_SPELLS) ? _spellSlots[slot] : 0;
    }

    uint32 const* GetSpells() const { return _spellSlots; }

    // Cooldown after a Signal (cast triggered, so the spell system started none).
    void StartSignalCooldown(uint32 spellId, uint32 minMs)
    {
        if (SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId))
            ApplySpellCooldown(spellId, spellInfo, minMs);
    }

    void UpdateAI(uint32 diff) override
    {
        if (!me->IsAlive())
            return;

        if (_helpCryTimer > 0)
            _helpCryTimer -= diff;
        if (_tauntTimer > 0)
            _tauntTimer -= diff;
        if (_repositionTimer > 0)
            _repositionTimer -= diff;

        _resonanceTimer -= diff;
        if (_resonanceTimer <= 0)
        {
            _resonanceTimer = 1000;
            GetResonanceWantedStatuses(me, me->GetVictim(), _resonanceTeamWanted, _resonanceOwnWanted);
        }

        // Update owner reference
        _updateTimer -= diff;
        if (_updateTimer <= 0)
        {
            _updateTimer = 1000;
            if (!_owner || !_owner->IsInWorld())
            {
                if (ObjectGuid ownerGuid = me->GetOwnerGUID())
                    _owner = ObjectAccessor::GetPlayer(*me, ownerGuid);

                if (!_owner)
                {
                    me->DespawnOrUnsummon();
                    return;
                }
            }

            // Teleport back if too far from owner
            if (_owner && me->GetDistance(_owner) > 50.0f)
            {
                float x, y, z;
                _owner->GetClosePoint(x, y, z, me->GetCombatReach(), GetFollowDist(), GetFollowAngle());
                me->NearTeleportTo(x, y, z, me->GetOrientation());
            }
        }

        // Send health/power sync to owner addon
        _healthPowerSyncTimer -= diff;
        if (_healthPowerSyncTimer <= 0)
        {
            _healthPowerSyncTimer = 1000;
            if (_owner && _owner->IsInWorld())
            {
                SendGuardianHealthPower(_owner, _slotIndex,
                    me->GetHealth(), me->GetMaxHealth(),
                    me->GetPower(me->getPowerType()), me->GetMaxPower(me->getPowerType()),
                    static_cast<uint8>(me->getPowerType()));
            }
        }

        // In-combat behavior
        if (me->GetVictim())
        {
            if (!me->GetVictim()->IsAlive() ||
                !me->CanCreatureAttack(me->GetVictim()) ||
                (_owner && me->GetDistance(_owner) > 40.0f))
            {
                me->AttackStop();
                // Try the threat table first — if we already have threat on other
                // enemies, UpdateVictim() re-engages immediately with no gap.
                if (UpdateVictim())
                    return;
                // No threat table entries — fully leave combat so the player
                // is not held in combat by this guardian's lingering flag.
                _combatCheckTimer = 0;
                me->CombatStop(true);
                me->GetMotionMaster()->Clear();
                if (_owner)
                    me->GetMotionMaster()->MoveFollow(_owner, GetFollowDist(), GetFollowAngle());
                return;
            }

            // Mid-combat retargeting
            _retargetTimer -= diff;
            if (_retargetTimer <= 0 && _owner)
            {
                _retargetTimer = 500;

                if (_archetype == ARCHETYPE_DPS || _archetype == ARCHETYPE_HEALER)
                {
                    // DPS/Healer: follow owner's target swaps
                    Unit* ownerTarget = _owner->GetVictim();
                    if (ownerTarget && ownerTarget != me->GetVictim() &&
                        ownerTarget->IsAlive() && me->CanCreatureAttack(ownerTarget))
                    {
                        if (_archetype != ARCHETYPE_HEALER || HasEstablishedTank(ownerTarget))
                            AttackStart(ownerTarget);
                    }
                    // Healer: also follow fellow guardians' targets
                    else if (_archetype == ARCHETYPE_HEALER && !me->GetVictim())
                    {
                        if (Unit* allyTarget = FindAllyTarget())
                        {
                            if (HasEstablishedTank(allyTarget))
                                AttackStart(allyTarget);
                        }
                    }
                }
                else if (_archetype == ARCHETYPE_TANK)
                {
                    // Tank: switch to peel mobs attacking owner or pet
                    Unit* ownerAttacker = _owner->getAttackerForHelper();
                    if (!ownerAttacker)
                        if (Pet* pet = _owner->GetPet())
                            ownerAttacker = pet->getAttackerForHelper();
                    if (ownerAttacker && ownerAttacker != me->GetVictim() &&
                        ownerAttacker->IsAlive() && me->CanCreatureAttack(ownerAttacker))
                    {
                        me->AddThreat(ownerAttacker, 200.0f);
                        AttackStart(ownerAttacker);
                    }
                }
            }

            switch (_archetype)
            {
                case ARCHETYPE_TANK:   UpdateTankAI(diff);   break;
                case ARCHETYPE_HEALER: UpdateHealerAI(diff); break;
                default:               UpdateDpsAI(diff);    break;
            }
        }
        else
        {
            // Out of combat — regenerate
            _regenTimer -= diff;
            if (_regenTimer <= 0)
            {
                _regenTimer = 2000;

                if (me->GetHealth() < me->GetMaxHealth())
                {
                    uint32 regenAmount = me->GetMaxHealth() * 6 / 100;
                    if (regenAmount < 1) regenAmount = 1;
                    me->SetHealth(std::min(me->GetHealth() + regenAmount, me->GetMaxHealth()));
                }

                // Power regen based on type
                Powers pType = me->getPowerType();
                switch (pType)
                {
                    case POWER_MANA:
                        if (me->GetMaxPower(POWER_MANA) > 0 && me->GetPower(POWER_MANA) < me->GetMaxPower(POWER_MANA))
                        {
                            uint32 manaRegen = me->GetMaxPower(POWER_MANA) * 6 / 100;
                            if (manaRegen < 1) manaRegen = 1;
                            me->SetPower(POWER_MANA, std::min(me->GetPower(POWER_MANA) + static_cast<int32>(manaRegen),
                                                               me->GetMaxPower(POWER_MANA)));
                        }
                        break;
                    case POWER_RAGE:
                        // Decay 2 rage per tick out of combat (like players)
                        if (me->GetPower(POWER_RAGE) > 0)
                        {
                            int32 newRage = me->GetPower(POWER_RAGE) - 20; // 20 = 2.0 rage in internal units
                            me->SetPower(POWER_RAGE, std::max(0, newRage));
                        }
                        break;
                    case POWER_ENERGY:
                        // Regen 20 energy per 2s (like rogues)
                        if (me->GetPower(POWER_ENERGY) < me->GetMaxPower(POWER_ENERGY))
                            me->SetPower(POWER_ENERGY, std::min(me->GetPower(POWER_ENERGY) + 20,
                                                                 me->GetMaxPower(POWER_ENERGY)));
                        break;
                    case POWER_FOCUS:
                        // Regen 5 focus per 2s (like hunter pets)
                        if (me->GetPower(POWER_FOCUS) < me->GetMaxPower(POWER_FOCUS))
                            me->SetPower(POWER_FOCUS, std::min(me->GetPower(POWER_FOCUS) + 5,
                                                                me->GetMaxPower(POWER_FOCUS)));
                        break;
                    default:
                        break;
                }
            }

            // Look for threats to owner
            _combatCheckTimer -= diff;
            if (_combatCheckTimer <= 0)
            {
                _combatCheckTimer = 500;

                if (_owner)
                {
                    if (_archetype == ARCHETYPE_HEALER)
                    {
                        // Healer: engage any tanked target from owner, pet, or allies
                        Pet* ownerPet = _owner->GetPet();
                        Unit* petAttacker = (ownerPet && ownerPet->IsAlive()) ? ownerPet->getAttackerForHelper() : nullptr;
                        Unit* petVictim   = (ownerPet && ownerPet->IsAlive()) ? ownerPet->GetVictim() : nullptr;
                        Unit* candidates[] = {
                            _owner->getAttackerForHelper(),
                            _owner->GetVictim(),
                            petAttacker,
                            petVictim,
                            FindAllyTarget()
                        };
                        for (Unit* c : candidates)
                        {
                            if (c && me->CanCreatureAttack(c) && HasEstablishedTank(c))
                            {
                                AttackStart(c);
                                return;
                            }
                        }

                        // Healer: heal out of combat if owner, pet, or any ally is hurt
                        auto needsHealing = [](Unit* u) { return u && u->IsAlive() && u->GetHealthPct() < 90.0f; };
                        bool shouldHeal = needsHealing(_owner) || needsHealing(me);
                        if (!shouldHeal && ownerPet)
                            shouldHeal = needsHealing(ownerPet);
                        if (!shouldHeal)
                        {
                            CapturedGuardianData* gdata = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
                            for (uint8 gi = 0; gi < MAX_GUARDIAN_SLOTS && !shouldHeal; ++gi)
                            {
                                GuardianSlotData& gs = gdata->slots[gi];
                                if (!gs.IsActive() || gs.guardianGuid == me->GetGUID()) continue;
                                Creature* ally = ObjectAccessor::GetCreature(*me, gs.guardianGuid);
                                shouldHeal = needsHealing(ally);
                            }
                        }
                        if (shouldHeal)
                            DoCastHealingSpells(true);

                        // Also heal a friendly injured NPC the player has targeted (lowest priority)
                        DoCastTargetedNPCHeal();
                    }
                    else if (_archetype == ARCHETYPE_TANK)
                    {
                        // Tank: pull mobs off the player or pet first
                        Unit* ownerOrPetAttacker = _owner->getAttackerForHelper();
                        if (!ownerOrPetAttacker)
                            if (Pet* pet = _owner->GetPet())
                                ownerOrPetAttacker = pet->getAttackerForHelper();
                        if (ownerOrPetAttacker)
                        {
                            if (me->CanCreatureAttack(ownerOrPetAttacker))
                            {
                                me->AddThreat(ownerOrPetAttacker, 200.0f);
                                AttackStart(ownerOrPetAttacker);
                                return;
                            }
                        }

                        // Tank: pull mobs off non-tank guardians
                        if (Unit* allyAttacker = FindAllyAttacker(/*excludeTanks=*/true))
                        {
                            me->AddThreat(allyAttacker, 200.0f);
                            AttackStart(allyAttacker);
                            return;
                        }

                        // Tank: defend self from attackers
                        for (Unit* attacker : me->getAttackers())
                        {
                            if (attacker && attacker->IsAlive() && me->CanCreatureAttack(attacker))
                            {
                                me->AddThreat(attacker, 100.0f);
                                AttackStart(attacker);
                                return;
                            }
                        }
                    }
                    else
                    {
                        // DPS: owner's target, owner's attacker, pet's attacker, ally's attacker
                        Pet* ownerPet = _owner->GetPet();
                        Unit* petTarget   = (ownerPet && ownerPet->IsAlive()) ? ownerPet->GetVictim() : nullptr;
                        Unit* petAttacker = (ownerPet && ownerPet->IsAlive()) ? ownerPet->getAttackerForHelper() : nullptr;
                        Unit* candidates[] = {
                            _owner->GetVictim(),
                            _owner->getAttackerForHelper(),
                            petTarget,
                            petAttacker,
                            FindAllyAttacker()
                        };
                        for (Unit* c : candidates)
                        {
                            if (c && me->CanCreatureAttack(c))
                            {
                                AttackStart(c);
                                return;
                            }
                        }

                        // DPS: defend self from attackers
                        for (Unit* attacker : me->getAttackers())
                        {
                            if (attacker && attacker->IsAlive() && me->CanCreatureAttack(attacker))
                            {
                                me->AddThreat(attacker, 100.0f);
                                AttackStart(attacker);
                                return;
                            }
                        }

                        // DPS: heal self, owner, or guardians out of combat if anyone is hurt
                        DoCastEmergencyHeals(90.0f, true);
                    }
                }
            }

            // Follow owner
            if (_owner && me->GetMotionMaster()->GetCurrentMovementGeneratorType() != FOLLOW_MOTION_TYPE)
                me->GetMotionMaster()->MoveFollow(_owner, GetFollowDist(), GetFollowAngle());
        }

        // Check summoned creatures — stop them from attacking the owner
        _summonCheckTimer -= diff;
        if (_summonCheckTimer <= 0 && _owner && !_summonedGuids.empty())
        {
            _summonCheckTimer = 500;

            for (auto it = _summonedGuids.begin(); it != _summonedGuids.end(); )
            {
                Creature* summon = ObjectAccessor::GetCreature(*me, *it);

                if (!summon || !summon->IsAlive() || !summon->IsInWorld())
                {
                    it = _summonedGuids.erase(it);
                    continue;
                }

                if (summon->GetVictim() == _owner)
                {
                    summon->GetThreatMgr().ClearAllThreat();
                    summon->AttackStop();
                    summon->SetFaction(_owner->GetFaction());

                    if (Unit* myVictim = me->GetVictim())
                    {
                        if (CreatureAI* ai = summon->AI())
                            ai->AttackStart(myVictim);
                    }
                }

                ++it;
            }
        }
    }

    void JustSummoned(Creature* summon) override
    {
        if (!summon || !_owner)
            return;

        // Minion-type summons are registered in the guardian's control set, which requires the guardian to stay their
        // owner: re-parenting them makes SetMinion(false) bail on despawn and leaves a dangling pointer behind.
        // Keeping the guardian as owner also lets the core unsummon them along with it.
        if (!summon->HasUnitTypeMask(UNIT_MASK_MINION))
            summon->SetOwnerGUID(_owner->GetGUID());

        summon->SetCreatorGUID(_owner->GetGUID());
        summon->SetFaction(_owner->GetFaction());
        summon->RemoveUnitFlag(UNIT_FLAG_IMMUNE_TO_PC);
        summon->SetImmuneToPC(false);
        summon->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_PLAYER_CONTROLLED);
        summon->GetThreatMgr().ClearAllThreat();
        summon->SetReactState(REACT_DEFENSIVE);

        if (Unit* victim = me->GetVictim())
            summon->AI()->AttackStart(victim);

        _summonedGuids.push_back(summon->GetGUID());
    }

    void SummonedCreatureDespawn(Creature* summon) override
    {
        if (summon)
        {
            auto it = std::find(_summonedGuids.begin(), _summonedGuids.end(), summon->GetGUID());
            if (it != _summonedGuids.end())
                _summonedGuids.erase(it);
        }
    }

    void AttackStart(Unit* target) override
    {
        if (!target || !me->CanCreatureAttack(target))
            return;

        // Healer refuses to engage unless someone else is already tanking
        if (_archetype == ARCHETYPE_HEALER && !HasEstablishedTank(target))
            return;

        if (me->Attack(target, true))
        {
            // Ranged DPS and healers with ranged spells keep their distance
            if (_preferredRange > 5.0f &&
                ((_archetype == ARCHETYPE_DPS && _rangedDps) || _archetype == ARCHETYPE_HEALER))
            {
                me->GetMotionMaster()->MoveChase(target, _preferredRange);
            }
            else
                me->GetMotionMaster()->MoveChase(target);
        }
    }

    void EnterEvadeMode(EvadeReason /*why*/) override
    {
        // Don't evade if we already re-engaged a new target — the engine may trigger
        // evade cleanup for the previous mob in the same tick we called AttackStart.
        if (me->GetVictim() && me->GetVictim()->IsAlive())
            return;

        // CombatStop(true) clears the combat flag and threat list; AttackStop() alone
        // does not, which would leave the player stuck in combat after the fight ends.
        me->CombatStop(true);
        me->GetMotionMaster()->Clear();
        if (_owner)
            me->GetMotionMaster()->MoveFollow(_owner, GetFollowDist(), GetFollowAngle());
    }

    void JustEngagedWith(Unit* /*who*/) override { }

    void KilledUnit(Unit* victim) override
    {
        if (_owner && victim && victim->IsCreature())
        {
            Creature* killed = victim->ToCreature();
            killed->SetLootRecipient(_owner);
            killed->LowerPlayerDamageReq(killed->GetMaxHealth());
            TryLeechFromKill(_owner, killed);
        }
    }

    void SpellHit(Unit* /*caster*/, SpellInfo const* /*spellInfo*/) override { }

    void DamageTaken(Unit* /*attacker*/, uint32& /*damage*/, DamageEffectType /*damageType*/, SpellSchoolMask /*schoolMask*/) override
    {
        if (_archetype == ARCHETYPE_HEALER && _helpCryTimer <= 0)
        {
            me->Say("I'm under attack!", LANG_UNIVERSAL);
            _helpCryTimer = 10000;
        }
    }

    void DamageDealt(Unit* victim, uint32& /*damage*/, DamageEffectType /*damageType*/, SpellSchoolMask /*damageSchoolMask*/) override
    {
        if (victim && victim->IsCreature() && _owner)
        {
            Creature* target = victim->ToCreature();
            target->SetLootRecipient(_owner);
            target->LowerPlayerDamageReq(target->GetHealth());
        }
    }

    void JustDied(Unit* /*killer*/) override
    {
        if (_owner)
        {
            ChatHandler(_owner->GetSession()).PSendSysMessage("Your captured guardian has died.");

            CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
            GuardianSlotData& s = data->slots[_slotIndex];

            if (s.IsOccupied())
            {
                s.guardianGuid.Clear();
                s.guardianHealth = 1;
                s.dismissed = true;
                SaveGuardianSlotToDb(_owner, &s, _slotIndex);
                SendGuardianDismiss(_owner, _slotIndex);
            }
        }
    }

private:
    // Enemies this guardian is in PvE combat with. Player-summoned guardians have no
    // threat list of their own, so combat references are the source of truth.
    std::vector<Unit*> GetCombatEnemies() const
    {
        std::vector<Unit*> enemies;
        for (auto const& [guid, ref] : me->GetCombatManager().GetPvECombatRefs())
            if (Unit* enemy = ref->GetOther(me))
                enemies.push_back(enemy);
        return enemies;
    }

    // Check if the target has established threat from the owner or any friendly combatant.
    // Only called on targets already known to be owner-related, so just verify
    // someone is actively tanking (has meaningful threat on the target's threat list).
    bool HasEstablishedTank(Unit* target)
    {
        if (!target || !target->IsCreature())
            return false;

        ThreatManager const& threatMgr = target->GetThreatMgr();
        if (threatMgr.IsThreatListEmpty())
            return false;

        // Top threat holder has established aggro — healer is safe to assist
        ThreatReference const* topRef = *threatMgr.GetSortedThreatList().begin();
        return topRef && topRef->GetVictim() && topRef->GetVictim() != me &&
               topRef->GetThreat() > 0.0f;
    }

    // Check if a spell has zero power cost
    bool IsFreeCostSpell(SpellInfo const* spellInfo)
    {
        if (!spellInfo)
            return false;

        return spellInfo->ManaCost == 0 &&
               spellInfo->ManaCostPercentage == 0 &&
               spellInfo->ManaCostPerlevel == 0;
    }

    // Returns true for any spell whose primary purpose is restoring health.
    // Covers HEAL (direct), HEAL_PCT (% max HP), HEAL_MAX_HEALTH (full restore),
    // and PERIODIC_HEAL auras (HoTs). Used to detect heals and exclude them
    // from buff/debuff paths.
    bool IsHealingSpell(SpellInfo const* spellInfo)
    {
        if (!spellInfo)
            return false;

        return spellInfo->HasEffect(SPELL_EFFECT_HEAL) ||
               spellInfo->HasEffect(SPELL_EFFECT_HEAL_PCT) ||
               spellInfo->HasEffect(SPELL_EFFECT_HEAL_MAX_HEALTH) ||
               spellInfo->HasAura(SPELL_AURA_PERIODIC_HEAL);
    }

    // Check if a spell is ranged (max range > 5 yards, non-melee)
    bool IsRangedSpell(SpellInfo const* spellInfo)
    {
        if (!spellInfo)
            return false;

        return spellInfo->GetMaxRange(false) > 5.0f &&
               spellInfo->DmgClass != SPELL_DAMAGE_CLASS_MELEE;
    }

    static bool IsCCSpell(SpellInfo const* spellInfo)
    {
        for (uint8 eff = 0; eff < MAX_SPELL_EFFECTS; ++eff)
        {
            if (spellInfo->Effects[eff].Effect == SPELL_EFFECT_INTERRUPT_CAST)
                return true;
            AuraType aura = AuraType(spellInfo->Effects[eff].ApplyAuraName);
            if (aura == SPELL_AURA_MOD_STUN ||
                aura == SPELL_AURA_MOD_FEAR ||
                aura == SPELL_AURA_MOD_CONFUSE)
                return true;
        }
        return false;
    }

    // Recalculate preferred ranged distance from taught spells.
    // Used by ranged DPS stance and healers (healers always prefer range).
    void RecalcPreferredRange()
    {
        _preferredRange = 0.0f;
        _recoveryRange  = 0.0f;
        if (!_rangedDps && _archetype != ARCHETYPE_HEALER)
            return;

        float smallestMax = 999.0f;
        float biggestMin  = 0.0f;
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            if (!_spellSlots[i])
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(_spellSlots[i]);
            if (!spellInfo || spellInfo->IsPositive())
                continue;

            if (IsRangedSpell(spellInfo))
            {
                float maxRange = spellInfo->GetMaxRange(false);
                if (maxRange < smallestMax)
                    smallestMax = maxRange;

                float minRange = spellInfo->GetMinRange(false);
                if (minRange > biggestMin)
                    biggestMin = minRange;
            }
        }

        if (smallestMax < 999.0f)
            _preferredRange = smallestMax * 0.8f; // stay slightly inside max range

        // Recovery range: just past the biggest minimum range so all
        // ranged spells can fire.  Used for deadzone retreat distance
        // and for re-engaging at range after melee.
        _recoveryRange = biggestMin + 3.0f;
    }

    // Find an enemy attacking a fellow guardian or the owner's pet.
    // If excludeTanks is true, skips guardians with tank archetype (for tank peeling).
    Unit* FindAllyAttacker(bool excludeTanks = false)
    {
        if (!_owner)
            return nullptr;

        // Check owner's pet first
        if (Pet* pet = _owner->GetPet())
        {
            if (pet->IsAlive())
            {
                for (Unit* attacker : pet->getAttackers())
                {
                    if (attacker && attacker->IsAlive() && me->CanCreatureAttack(attacker))
                        return attacker;
                }
            }
        }

        CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
        {
            GuardianSlotData& s = data->slots[i];
            if (!s.IsActive() || s.guardianGuid == me->GetGUID())
                continue;
            if (excludeTanks && s.archetype == ARCHETYPE_TANK)
                continue;

            Creature* ally = ObjectAccessor::GetCreature(*me, s.guardianGuid);
            if (!ally || !ally->IsAlive())
                continue;

            for (Unit* attacker : ally->getAttackers())
            {
                if (attacker && attacker->IsAlive() && me->CanCreatureAttack(attacker))
                    return attacker;
            }
        }
        return nullptr;
    }

    // Find a target that a fellow guardian or the owner's pet is actively fighting
    Unit* FindAllyTarget()
    {
        if (!_owner)
            return nullptr;

        // Check owner's pet first
        if (Pet* pet = _owner->GetPet())
        {
            if (pet->IsAlive() && pet->IsInCombat())
            {
                Unit* petTarget = pet->GetVictim();
                if (petTarget && petTarget->IsAlive() && me->CanCreatureAttack(petTarget))
                    return petTarget;
            }
        }

        CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
        {
            GuardianSlotData& s = data->slots[i];
            if (!s.IsActive() || s.guardianGuid == me->GetGUID())
                continue;

            Creature* ally = ObjectAccessor::GetCreature(*me, s.guardianGuid);
            if (!ally || !ally->IsAlive() || !ally->IsInCombat())
                continue;

            Unit* allyTarget = ally->GetVictim();
            if (allyTarget && allyTarget->IsAlive() && me->CanCreatureAttack(allyTarget))
                return allyTarget;
        }
        return nullptr;
    }

    // Equip a fallback weapon if the spell requires one and the creature lacks it
    void EquipFallbackWeaponForSpell(uint32 spellId)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            return;

        // Check for ranged weapon need: DmgClass ranged, or uses ranged slot, or auto-repeat
        bool needsRanged = (spellInfo->DmgClass == SPELL_DAMAGE_CLASS_RANGED &&
                            spellInfo->IsRangedWeaponSpell()) ||
                           spellInfo->HasAttribute(SPELL_ATTR0_USES_RANGED_SLOT);

        if (needsRanged && !me->HasWeapon(RANGED_ATTACK))
        {
            // 2504 = Worn Shortbow (common item in all AzerothCore DBs)
            me->SetUInt32Value(UNIT_VIRTUAL_ITEM_SLOT_ID + 2, 2504);
            return;
        }

        // Check for melee weapon need: DmgClass melee with weapon damage effects
        bool needsMelee = spellInfo->DmgClass == SPELL_DAMAGE_CLASS_MELEE &&
                          (spellInfo->HasEffect(SPELL_EFFECT_WEAPON_DAMAGE) ||
                           spellInfo->HasEffect(SPELL_EFFECT_WEAPON_DAMAGE_NOSCHOOL) ||
                           spellInfo->HasEffect(SPELL_EFFECT_NORMALIZED_WEAPON_DMG) ||
                           spellInfo->HasAttribute(SPELL_ATTR3_REQUIRES_MAIN_HAND_WEAPON));

        if (needsMelee && !me->HasWeapon(BASE_ATTACK))
        {
            // 25 = Worn Shortsword (common item in all AzerothCore DBs)
            me->SetUInt32Value(UNIT_VIRTUAL_ITEM_SLOT_ID, 25);
        }
    }

    void UpdateDpsAI(uint32 /*diff*/)
    {
        if (_rangedDps && _preferredRange > 5.0f)
            UpdateRangedDpsAI();
        else
            UpdateMeleeDpsAI();
    }

    void UpdateMeleeDpsAI()
    {
        // If MoveChase was wiped (e.g. by a stale EnterEvadeMode) while we
        // still have a living target we can't reach, re-issue it.
        Unit* victim = me->GetVictim();
        if (victim && !me->IsWithinMeleeRange(victim) &&
            me->GetMotionMaster()->GetCurrentMovementGeneratorType() != CHASE_MOTION_TYPE)
        {
            me->GetMotionMaster()->MoveChase(victim);
        }

        DoMeleeAttackIfReady();

        // Priority 1: Emergency heal self or a fellow guardian below 35%
        if (DoCastEmergencyHeals())
            return;

        // Priority 2: Buff allies (owner + other guardians + self) — e.g. Fire Shield
        if (DoCastAllyBuffs())
            return;

        // Priority 3: Self buffs
        if (DoCastSelfBuffs())
            return;

        // Priority 4: CC spells (interrupt/stun priority casters, then any caster, else skip if long CD)
        if (DoCastCCSpells()) return;

        // Priority 5: Debuffs on current target
        DoCastDebuffSpells();

        // Priority 6: Offensive damage spells
        DoCastOffensiveSpells();
    }

    void UpdateRangedDpsAI()
    {
        // Target too close — decide whether to retreat or close to melee.
        Unit* victim = me->GetVictim();
        bool tooClose = victim && _recoveryRange > 5.0f &&
            me->IsWithinDistInMap(victim, _recoveryRange);

        // Clear stale retreat tracking when we're at safe distance
        if (!tooClose)
            _retreatPending = false;

        if (tooClose &&
            _repositionTimer <= 0 &&
            !me->HasUnitState(UNIT_STATE_CASTING))
        {
            bool enemyTargetingUs = victim->GetVictim() == me;
            float curDist = me->GetDistance(victim);

            // Check if a previous retreat failed — did the guardian
            // actually move from its pre-retreat position?
            if (_retreatPending)
            {
                _retreatPending = false;
                float moved = me->GetDistance2d(
                    _preRetreatPos.GetPositionX(),
                    _preRetreatPos.GetPositionY());
                if (moved < 0.5f)
                {
                    // Retreat didn't work — give up and close to melee
                    _repositionTimer = 3000;
                    me->GetMotionMaster()->MoveChase(victim, 0.0f);
                    return;
                }
            }

            if (enemyTargetingUs)
            {
                // Enemy is on us — close to melee, no point kiting.
                if (!me->IsWithinMeleeRange(victim))
                {
                    _repositionTimer = 1000;
                    me->GetMotionMaster()->MoveChase(victim, 0.0f);
                }
            }
            else
            {
                // Someone else has aggro — back away to recovery range.
                _repositionTimer = 2000;
                float retreatDist = _recoveryRange - curDist;
                if (retreatDist < 3.0f)
                    retreatDist = 3.0f;

                float awayAngle = victim->GetAngle(me) - me->GetOrientation();
                Position pos = me->GetFirstCollisionPosition(
                    retreatDist, awayAngle);

                _preRetreatPos = me->GetPosition();
                _retreatPending = true;
                me->GetMotionMaster()->MovePoint(0, pos.GetPositionX(),
                    pos.GetPositionY(), pos.GetPositionZ());
            }
        }

        // Priority 1: Emergency heal self or a fellow guardian below 35%
        if (DoCastEmergencyHeals())
            return;

        // Priority 2: CC spells (interrupt/stun priority casters, then any caster, else skip if long CD)
        if (DoCastCCSpells())
            return;

        // Priority 3: Ranged offensive spells
        if (DoCastRangedOffensiveSpells())
            return;

        // Priority 4: Buff allies
        if (DoCastAllyBuffs())
            return;

        // Priority 5: Self buffs
        if (DoCastSelfBuffs())
            return;

        // Priority 6: Debuffs on current target
        DoCastDebuffSpells();

        // Fallback: melee if enemy is close
        DoMeleeAttackIfReady();
        DoCastOffensiveSpells();
    }


    void UpdateTankAI(uint32 /*diff*/)
    {
        DoMeleeAttackIfReady();

        if (_owner)
        {
            // Collect ally GUIDs (owner + all active guardians except self)
            std::vector<ObjectGuid> allyGuids;
            allyGuids.push_back(_owner->GetGUID());

            CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
            for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
            {
                GuardianSlotData& s = data->slots[i];
                if (s.IsActive() && s.guardianGuid != me->GetGUID())
                    allyGuids.push_back(s.guardianGuid);
            }

            // For every enemy on our threat list, check if it's attacking an ally
            // and inject threat to pull it off them
            Unit* tauntTarget = nullptr;
            for (Unit* enemy : GetCombatEnemies())
            {
                Unit* enemyVictim = enemy->GetVictim();
                if (!enemyVictim || enemyVictim == me)
                    continue;

                for (ObjectGuid const& allyGuid : allyGuids)
                {
                    if (enemyVictim->GetGUID() == allyGuid)
                    {
                        // Inject enough threat to overtake the current top holder
                        if (enemy->CanHaveThreatList())
                            enemy->GetThreatMgr().AddThreat(me, 100.0f);

                        // Remember the first enemy attacking an ally for taunt
                        if (!tauntTarget)
                            tauntTarget = enemy;
                        break;
                    }
                }
            }

            // Simulated taunt: if an enemy is still attacking an ally and we have
            // no player-taught taunt spell, force the enemy to target us periodically
            if (tauntTarget && !_hasTauntSpell && _tauntTimer <= 0 &&
                tauntTarget->IsCreature() && tauntTarget->CanHaveThreatList())
            {
                ThreatManager& tauntMgr = tauntTarget->GetThreatMgr();
                tauntMgr.MatchUnitThreatToHighestThreat(me);
                tauntMgr.AddThreat(me, 500.0f);
                _tauntTimer = 8000;

                // Switch to attacking the taunted target
                AttackStart(tauntTarget);
            }
        }

        DoCastSelfBuffs();
        if (DoCastCCSpells()) return;
        DoCastOffensiveSpells();
    }

    void UpdateHealerAI(uint32 /*diff*/)
    {
        // Priority 1: Heal owner/self/allies if needed
        if (DoCastHealingSpells())
            return;

        // Priority 2: Dispel debuffs from allies
        if (DoCastDispelSpells())
            return;

        // Priority 3: Buff allies (owner + other guardians)
        if (DoCastAllyBuffs())
            return;

        // Priority 4: Maintain self buffs
        if (DoCastSelfBuffs())
            return;

        // Priority 5: Debuff current target
        if (DoCastDebuffSpells())
            return;

        // Priority 6: Conservative attack — prefer ranged if available, else melee
        if (_preferredRange > 5.0f && DoCastFreeOffensiveSpells(true))
            return;

        DoMeleeAttackIfReady();
        DoCastFreeOffensiveSpells();

        // Priority 7: Heal player-targeted friendly injured NPC (lowest priority)
        DoCastTargetedNPCHeal();
    }

    // Lowest-priority healer action: heal a friendly injured NPC the player has targeted.
    // Only triggers when no higher-priority heal target exists and the player's selection
    // is a non-guardian creature that is friendly and below full HP.
    bool DoCastTargetedNPCHeal()
    {
        if (me->HasUnitState(UNIT_STATE_CASTING) || !_owner)
            return false;

        Unit* selected = _owner->GetSelectedUnit();
        if (!selected || !selected->IsAlive())
            return false;

        // Must be a creature, not a player
        Creature* npc = selected->ToCreature();
        if (!npc)
            return false;

        // Skip captured guardians — already handled by DoCastHealingSpells
        if (npc->GetOwnerGUID() == _owner->GetGUID())
            return false;

        // Must be friendly and actually injured — check from owner's perspective,
        // since the guardian's faction may differ from the player's
        if (!_owner->IsFriendlyTo(npc))
            return false;

        if (npc->IsFullHealth())
            return false;

        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId) continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo) continue;

            bool isDirectHeal = spellInfo->IsPositive() && (
                spellInfo->HasEffect(SPELL_EFFECT_HEAL) ||
                spellInfo->HasEffect(SPELL_EFFECT_HEAL_PCT) ||
                spellInfo->HasEffect(SPELL_EFFECT_HEAL_MAX_HEALTH));
            bool isHoT        = spellInfo->IsPositive() && spellInfo->HasAura(SPELL_AURA_PERIODIC_HEAL);
            bool isShield     = spellInfo->IsPositive() && spellInfo->HasAura(SPELL_AURA_SCHOOL_ABSORB);
            if (!isDirectHeal && !isHoT && !isShield)
                continue;

            if (me->HasSpellCooldown(spellId))
                continue;

            if ((isHoT || isShield) && npc->HasAura(spellId, me->GetGUID()))
                continue;

            float maxRange = spellInfo->GetMaxRange(true);
            if (maxRange > 0.0f && !me->IsWithinDist(npc, maxRange))
                continue;

            if (!me->IsWithinLOSInMap(npc))
                continue;

            me->CastSpell(npc, spellId, false);
            ApplySpellCooldown(spellId, spellInfo);
            return true;
        }

        return false;
    }

    void DoCastOffensiveSpells()
    {
        if (me->HasUnitState(UNIT_STATE_CASTING))
            return;

        Unit* target = me->GetVictim();
        if (!target)
            return;

        SpellInfo const* bestInfo = nullptr;
        int32 bestScore = 0;
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo || !spellInfo->CanBeUsedInCombat())
                continue;

            if (spellInfo->IsPositive())
                continue;

            if (IsCCSpell(spellInfo))
                continue;

            if (me->HasSpellCooldown(spellId))
                continue;

            if (spellInfo->GetMaxRange(false) > 0 &&
                !me->IsWithinDistInMap(target, spellInfo->GetMaxRange(false)))
                continue;

            bool isPeriodic = spellInfo->HasAura(SPELL_AURA_PERIODIC_DAMAGE) ||
                              spellInfo->HasAura(SPELL_AURA_PERIODIC_LEECH) ||
                              spellInfo->HasAura(SPELL_AURA_PERIODIC_DAMAGE_PERCENT);
            if (isPeriodic && target->HasAura(spellId, me->GetGUID()))
                continue;

            int32 const score = ResonanceSpellScore(spellInfo, i);
            if (!bestInfo || score > bestScore)
            {
                bestInfo = spellInfo;
                bestScore = score;
            }
        }

        if (!bestInfo)
            return;

        me->CastSpell(target, bestInfo->Id, false);
        ApplySpellCooldown(bestInfo->Id, bestInfo);
    }

    bool DoCastRangedOffensiveSpells()
    {
        if (me->HasUnitState(UNIT_STATE_CASTING))
            return false;

        Unit* target = me->GetVictim();
        if (!target)
            return false;

        SpellInfo const* bestInfo = nullptr;
        int32 bestScore = 0;
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo || !spellInfo->CanBeUsedInCombat())
                continue;

            if (spellInfo->IsPositive())
                continue;

            if (IsCCSpell(spellInfo))
                continue;

            // Only cast ranged spells in this pass
            if (!IsRangedSpell(spellInfo))
                continue;

            if (me->HasSpellCooldown(spellId))
                continue;

            if (!me->IsWithinDistInMap(target, spellInfo->GetMaxRange(false)))
                continue;

            // Skip if target is inside spell's minimum range
            float minRange = spellInfo->GetMinRange(false);
            if (minRange > 0.0f && me->IsWithinDistInMap(target, minRange))
                continue;

            bool isPeriodic = spellInfo->HasAura(SPELL_AURA_PERIODIC_DAMAGE) ||
                              spellInfo->HasAura(SPELL_AURA_PERIODIC_LEECH) ||
                              spellInfo->HasAura(SPELL_AURA_PERIODIC_DAMAGE_PERCENT);
            if (isPeriodic && target->HasAura(spellId, me->GetGUID()))
                continue;

            int32 const score = ResonanceSpellScore(spellInfo, i);
            if (!bestInfo || score > bestScore)
            {
                bestInfo = spellInfo;
                bestScore = score;
            }
        }

        if (!bestInfo)
            return false;

        me->CastSpell(target, bestInfo->Id, false);
        ApplySpellCooldown(bestInfo->Id, bestInfo);
        return true;
    }

    bool DoCastFreeOffensiveSpells(bool rangedOnly = false)
    {
        if (me->HasUnitState(UNIT_STATE_CASTING))
            return false;

        Unit* target = me->GetVictim();
        if (!target)
            return false;

        SpellInfo const* bestInfo = nullptr;
        int32 bestScore = 0;
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo || !spellInfo->CanBeUsedInCombat())
                continue;

            if (spellInfo->IsPositive())
                continue;

            if (IsCCSpell(spellInfo))
                continue;

            if (!IsFreeCostSpell(spellInfo))
                continue;

            if (rangedOnly && !IsRangedSpell(spellInfo))
                continue;

            if (me->HasSpellCooldown(spellId))
                continue;

            if (spellInfo->GetMaxRange(false) > 0 &&
                !me->IsWithinDistInMap(target, spellInfo->GetMaxRange(false)))
                continue;

            // Skip if target is inside spell's minimum range
            float minRange = spellInfo->GetMinRange(false);
            if (minRange > 0.0f && me->IsWithinDistInMap(target, minRange))
                continue;

            bool isPeriodic = spellInfo->HasAura(SPELL_AURA_PERIODIC_DAMAGE) ||
                              spellInfo->HasAura(SPELL_AURA_PERIODIC_LEECH) ||
                              spellInfo->HasAura(SPELL_AURA_PERIODIC_DAMAGE_PERCENT);
            if (isPeriodic && target->HasAura(spellId, me->GetGUID()))
                continue;

            int32 const score = ResonanceSpellScore(spellInfo, i);
            if (!bestInfo || score > bestScore)
            {
                bestInfo = spellInfo;
                bestScore = score;
            }
        }

        if (!bestInfo)
            return false;

        me->CastSpell(target, bestInfo->Id, false);
        ApplySpellCooldown(bestInfo->Id, bestInfo);
        return true;
    }

    // DPS emergency heals: cast healing spells on self or fellow guardians below threshold.
    // Pass includeOwner=true (out-of-combat) to also heal the player.
    bool DoCastEmergencyHeals(float threshold = 35.0f, bool includeOwner = false)
    {
        if (me->HasUnitState(UNIT_STATE_CASTING))
            return false;

        Unit* healTarget = nullptr;
        float lowestPct  = threshold;

        auto Check = [&](Unit* u)
        {
            if (!u || !u->IsAlive()) return;
            float pct = u->GetHealthPct();
            if (pct < lowestPct)
            {
                lowestPct  = pct;
                healTarget = u;
            }
        };

        Check(me);
        if (_owner)
        {
            if (includeOwner)
                Check(_owner);
            CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
            for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
            {
                GuardianSlotData& s = data->slots[i];
                if (!s.IsActive() || s.guardianGuid == me->GetGUID())
                    continue;
                Check(ObjectAccessor::GetCreature(*me, s.guardianGuid));
            }
        }

        if (!healTarget)
            return false;

        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId) continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo) continue;

            bool isDirectHeal = spellInfo->IsPositive() && (
                spellInfo->HasEffect(SPELL_EFFECT_HEAL) ||
                spellInfo->HasEffect(SPELL_EFFECT_HEAL_PCT) ||
                spellInfo->HasEffect(SPELL_EFFECT_HEAL_MAX_HEALTH));
            bool isHoT        = spellInfo->IsPositive() && spellInfo->HasAura(SPELL_AURA_PERIODIC_HEAL);
            bool isShield     = spellInfo->IsPositive() && spellInfo->HasAura(SPELL_AURA_SCHOOL_ABSORB);
            if (!isDirectHeal && !isHoT && !isShield)
                continue;

            if (me->HasSpellCooldown(spellId))
                continue;

            if ((isHoT || isShield) && healTarget->HasAura(spellId, me->GetGUID()))
                continue;

            float maxRange = spellInfo->GetMaxRange(true);
            if (maxRange > 0.0f && !me->IsWithinDist(healTarget, maxRange))
                continue;
            if (!me->IsWithinLOSInMap(healTarget))
                continue;

            me->CastSpell(healTarget, spellId, false);
            ApplySpellCooldown(spellId, spellInfo);
            return true;
        }

        return false;
    }

    // Cast the best available healing spell on target.
    // shieldsFirst: do a shield-only pass before the general heal pass (used for critical player).
    bool TryCastHealSpellOn(Unit* target, bool shieldsFirst)
    {
        int numPasses = shieldsFirst ? 2 : 1;
        for (int pass = 0; pass < numPasses; ++pass)
        {
            for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
            {
                uint32 spellId = _spellSlots[i];
                if (!spellId) continue;

                SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
                if (!spellInfo) continue;

                bool isDirectHeal = spellInfo->IsPositive() && (
                    spellInfo->HasEffect(SPELL_EFFECT_HEAL) ||
                    spellInfo->HasEffect(SPELL_EFFECT_HEAL_PCT) ||
                    spellInfo->HasEffect(SPELL_EFFECT_HEAL_MAX_HEALTH));
                bool isHoT        = spellInfo->IsPositive() && spellInfo->HasAura(SPELL_AURA_PERIODIC_HEAL);
                bool isShield     = spellInfo->IsPositive() && spellInfo->HasAura(SPELL_AURA_SCHOOL_ABSORB);
                if (!isDirectHeal && !isHoT && !isShield)
                    continue;

                if (shieldsFirst && pass == 0 && !isShield) continue;
                if (shieldsFirst && pass == 1 && isShield)  continue;

                if (me->HasSpellCooldown(spellId))
                    continue;

                if ((isHoT || isShield) && target->HasAura(spellId, me->GetGUID()))
                    continue;

                float maxRange = spellInfo->GetMaxRange(true);
                if (maxRange > 0.0f && !me->IsWithinDist(target, maxRange))
                    continue;
                if (!me->IsWithinLOSInMap(target))
                    continue;

                me->CastSpell(target, spellId, false);
                ApplySpellCooldown(spellId, spellInfo);
                return true;
            }
        }
        return false;
    }

    // outOfCombat: phase-3 threshold widens from 50% to 90%.
    bool DoCastHealingSpells(bool outOfCombat = false)
    {
        if (me->HasUnitState(UNIT_STATE_CASTING))
            return false;

        // Phase 1: player critically low (< 25%) — shields first, then heals
        if (_owner && _owner->IsAlive() && _owner->GetHealthPct() < 25.0f)
        {
            if (TryCastHealSpellOn(_owner, /*shieldsFirst=*/true))
                return true;
        }

        // Phase 2: tank guardians below 70%
        if (_owner)
        {
            Unit* tankTarget  = nullptr;
            float lowestTank  = 70.0f;
            CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
            for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
            {
                GuardianSlotData& s = data->slots[i];
                if (!s.IsActive() || s.archetype != ARCHETYPE_TANK)
                    continue;
                Creature* ally = ObjectAccessor::GetCreature(*me, s.guardianGuid);
                if (!ally || !ally->IsAlive()) continue;
                float pct = ally->GetHealthPct();
                if (pct < lowestTank) { lowestTank = pct; tankTarget = ally; }
            }
            if (tankTarget && TryCastHealSpellOn(tankTarget, false))
                return true;
        }

        // Phase 3: everyone else — 50% in combat, 90% out of combat
        {
            float threshold = outOfCombat ? 90.0f : 50.0f;
            Unit* healTarget = nullptr;
            float lowestPct  = threshold;

            auto Check = [&](Unit* u)
            {
                if (!u || !u->IsAlive()) return;
                float pct = u->GetHealthPct();
                if (pct < lowestPct) { lowestPct = pct; healTarget = u; }
            };

            Check(me);
            if (_owner)
            {
                Check(_owner);
                Check(_owner->GetPet());
                CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
                for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
                {
                    GuardianSlotData& s = data->slots[i];
                    if (!s.IsActive() || s.guardianGuid == me->GetGUID()) continue;
                    Check(ObjectAccessor::GetCreature(*me, s.guardianGuid));
                }
            }

            if (healTarget)
                return TryCastHealSpellOn(healTarget, false);
        }

        return false;
    }

    bool DoCastDispelSpells()
    {
        if (me->HasUnitState(UNIT_STATE_CASTING) || !_owner)
            return false;

        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId) continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo || !spellInfo->IsPositive()) continue;
            if (me->HasSpellCooldown(spellId)) continue;

            // Identify SPELL_EFFECT_DISPEL and its type
            uint32 dispelType = DISPEL_NONE;
            for (uint8 eff = 0; eff < MAX_SPELL_EFFECTS; ++eff)
            {
                if (spellInfo->Effects[eff].Effect == SPELL_EFFECT_DISPEL)
                {
                    dispelType = spellInfo->Effects[eff].MiscValue;
                    break;
                }
            }
            if (dispelType == DISPEL_NONE) continue;

            uint32 dispelMask = SpellInfo::GetDispelMask(DispelType(dispelType));

            // Priority: owner > pet > fellow guardians > self
            Unit* dispelTarget = nullptr;

            auto TryTarget = [&](Unit* u)
            {
                if (dispelTarget || !u || !u->IsAlive()) return;
                DispelChargesList list;
                u->GetDispellableAuraList(me, dispelMask, list, spellInfo);
                if (!list.empty())
                    dispelTarget = u;
            };

            TryTarget(_owner);
            if (!dispelTarget)
            {
                TryTarget(_owner->GetPet());
                CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
                for (uint8 j = 0; j < MAX_GUARDIAN_SLOTS && !dispelTarget; ++j)
                {
                    GuardianSlotData& s = data->slots[j];
                    if (!s.IsActive()) continue;
                    TryTarget(ObjectAccessor::GetCreature(*me, s.guardianGuid));
                }
                TryTarget(me);
            }

            if (!dispelTarget) continue;

            float maxRange = spellInfo->GetMaxRange(true);
            if (maxRange > 0.0f && !me->IsWithinDist(dispelTarget, maxRange))
                continue;
            if (!me->IsWithinLOSInMap(dispelTarget))
                continue;

            me->CastSpell(dispelTarget, spellId, false);
            ApplySpellCooldown(spellId, spellInfo);
            return true;
        }
        return false;
    }

    bool DoCastSelfBuffs()
    {
        if (me->HasUnitState(UNIT_STATE_CASTING))
            return false;

        bool cast = false;
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo)
                continue;

            if (!spellInfo->IsPositive() || IsHealingSpell(spellInfo))
                continue;

            if (me->HasAura(spellId))
                continue;

            if (me->HasSpellCooldown(spellId))
                continue;

            me->CastSpell(me, spellId, false);
            ApplySpellCooldown(spellId, spellInfo);
            cast = true;
            break;
        }
        return cast;
    }

    bool DoCastAllyBuffs()
    {
        if (me->HasUnitState(UNIT_STATE_CASTING) || !_owner)
            return false;

        // Collect allies: owner + other active guardians
        std::vector<Unit*> allies;
        if (_owner->IsAlive())
            allies.push_back(_owner);

        CapturedGuardianData* data = _owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
        {
            GuardianSlotData& s = data->slots[i];
            if (!s.IsActive() || s.guardianGuid == me->GetGUID())
                continue;

            Creature* ally = ObjectAccessor::GetCreature(*me, s.guardianGuid);
            if (ally && ally->IsAlive() && me->IsWithinDistInMap(ally, 30.0f))
                allies.push_back(ally);
        }

        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo || !spellInfo->IsPositive())
                continue;

            // Skip heals — those are handled by DoCastHealingSpells
            if (IsHealingSpell(spellInfo))
                continue;

            // Must have an aura component to be a buff
            bool hasBuff = false;
            for (uint8 eff = 0; eff < MAX_SPELL_EFFECTS; ++eff)
            {
                if (spellInfo->Effects[eff].IsAura())
                {
                    hasBuff = true;
                    break;
                }
            }
            if (!hasBuff)
                continue;

            if (me->HasSpellCooldown(spellId))
                continue;

            // Find an ally missing this buff
            for (Unit* ally : allies)
            {
                if (ally->HasAura(spellId))
                    continue;

                me->CastSpell(ally, spellId, false);
                ApplySpellCooldown(spellId, spellInfo);
                return true;
            }
        }
        return false;
    }

    // Returns the first hostile unit in the threat list that is actively casting.
    // ccCastersOnly=true  → only units casting a stun/fear/confuse/interrupt spell.
    // ccCastersOnly=false → any unit casting a non-melee spell (interruptible).
    Unit* FindCastingEnemy(float maxRange, bool ccCastersOnly)
    {
        auto IsCastingCC = [](Unit* u) -> bool
        {
            for (int t = CURRENT_GENERIC_SPELL; t <= CURRENT_CHANNELED_SPELL; ++t)
            {
                Spell* sp = u->GetCurrentSpell(CurrentSpellTypes(t));
                if (!sp) continue;
                SpellInfo const* si = sp->GetSpellInfo();
                if (si && !si->IsPositive() && IsCCSpell(si))
                    return true;
            }
            return false;
        };

        for (Unit* enemy : GetCombatEnemies())
        {
            if (!enemy->IsAlive())
                continue;
            if (maxRange > 0.0f && !me->IsWithinDist(enemy, maxRange))
                continue;
            if (!me->IsValidAttackTarget(enemy))
                continue;

            if (ccCastersOnly)
            {
                if (IsCastingCC(enemy))
                    return enemy;
            }
            else
            {
                if (enemy->IsNonMeleeSpellCast(false))
                    return enemy;
            }
        }
        return nullptr;
    }

    bool DoCastCCSpells()
    {
        if (me->HasUnitState(UNIT_STATE_CASTING))
            return false;

        Unit* victim = me->GetVictim();

        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId) continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo || spellInfo->IsPositive()) continue;
            if (me->HasSpellCooldown(spellId)) continue;
            if (!IsCCSpell(spellInfo)) continue;

            float maxRange = spellInfo->GetMaxRange(false);

            // Priority 1: enemy actively casting a CC spell (counter their CC)
            Unit* ccTarget = FindCastingEnemy(maxRange, /*ccCastersOnly=*/true);

            // Priority 2: any enemy casting an interruptible spell
            if (!ccTarget)
                ccTarget = FindCastingEnemy(maxRange, /*ccCastersOnly=*/false);

            // Priority 3: no casting targets — only use if cooldown is short (≤ 10s)
            if (!ccTarget)
            {
                uint32 cd = std::max({spellInfo->RecoveryTime,
                                      spellInfo->CategoryRecoveryTime,
                                      spellInfo->StartRecoveryTime});
                if (cd > 10000)
                    continue;
                ccTarget = victim;
            }

            if (!ccTarget) continue;

            if (maxRange > 0.0f && !me->IsWithinDist(ccTarget, maxRange))
                continue;
            if (!me->IsWithinLOSInMap(ccTarget))
                continue;

            me->CastSpell(ccTarget, spellId, false);
            ApplySpellCooldown(spellId, spellInfo);
            return true;
        }
        return false;
    }

    bool DoCastDebuffSpells()
    {
        if (me->HasUnitState(UNIT_STATE_CASTING))
            return false;

        Unit* target = me->GetVictim();
        if (!target)
            return false;

        SpellInfo const* bestInfo = nullptr;
        int32 bestScore = 0;
        for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
        {
            uint32 spellId = _spellSlots[i];
            if (!spellId)
                continue;

            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
            if (!spellInfo || spellInfo->IsPositive())
                continue;

            // CC spells are handled exclusively by DoCastCCSpells
            if (IsCCSpell(spellInfo))
                continue;

            // Skip direct damage spells — those are handled by DoCastOffensiveSpells
            if (spellInfo->HasEffect(SPELL_EFFECT_SCHOOL_DAMAGE) ||
                spellInfo->HasEffect(SPELL_EFFECT_WEAPON_DAMAGE) ||
                spellInfo->HasEffect(SPELL_EFFECT_WEAPON_DAMAGE_NOSCHOOL) ||
                spellInfo->HasEffect(SPELL_EFFECT_NORMALIZED_WEAPON_DMG))
                continue;

            // Must have an aura component (debuff)
            bool hasDebuff = false;
            for (uint8 eff = 0; eff < MAX_SPELL_EFFECTS; ++eff)
            {
                if (spellInfo->Effects[eff].IsAura())
                {
                    hasDebuff = true;
                    break;
                }
            }
            if (!hasDebuff)
                continue;

            if (target->HasAura(spellId, me->GetGUID()))
                continue;

            if (me->HasSpellCooldown(spellId))
                continue;

            if (spellInfo->GetMaxRange(false) > 0 &&
                !me->IsWithinDistInMap(target, spellInfo->GetMaxRange(false)))
                continue;

            int32 const score = ResonanceSpellScore(spellInfo, i);
            if (!bestInfo || score > bestScore)
            {
                bestInfo = spellInfo;
                bestScore = score;
            }
        }

        if (!bestInfo)
            return false;

        me->CastSpell(target, bestInfo->Id, false);
        ApplySpellCooldown(bestInfo->Id, bestInfo);
        return true;
    }

    // Spell choice among usable slots: slot order, except that a spell building a status a Signal on the team is
    // waiting for goes first (a teammate's Signal before this guardian's own). Never fires a Signal itself.
    int32 ResonanceSpellScore(SpellInfo const* spellInfo, uint32 slot) const
    {
        uint32 const builds = GetResonanceSpellStatuses(spellInfo);
        int32 score = -int32(slot);
        if (builds & _resonanceTeamWanted)
            score += 2 * MAX_GUARDIAN_SPELLS;
        else if (builds & _resonanceOwnWanted)
            score += MAX_GUARDIAN_SPELLS;

        return score;
    }

    void ApplySpellCooldown(uint32 spellId, SpellInfo const* spellInfo, uint32 minMs = 0)
    {
        uint32 cooldown = spellInfo->RecoveryTime;
        if (spellInfo->CategoryRecoveryTime > cooldown)
            cooldown = spellInfo->CategoryRecoveryTime;
        if (spellInfo->StartRecoveryTime > cooldown)
            cooldown = spellInfo->StartRecoveryTime;
        if (cooldown == 0)
            cooldown = 2000;

        cooldown += urand(500, 1500);
        cooldown = std::max(cooldown, minMs);

        if (cooldown > 0)
            me->AddSpellCooldown(spellId, 0, cooldown);
    }

    Player* _owner;
    uint8 _archetype;
    uint8 _slotIndex;
    bool  _rangedDps;
    float _preferredRange;
    float _recoveryRange;   // biggest minRange among ranged spells + 3yd
    uint32 _spellSlots[MAX_GUARDIAN_SPELLS];
    int32 _updateTimer;
    int32 _combatCheckTimer;
    int32 _retargetTimer = 500;
    int32 _regenTimer;
    int32 _summonCheckTimer = 1000;
    int32 _helpCryTimer = 0;
    int32 _tauntTimer = 0;
    int32 _healthPowerSyncTimer = 1000;
    int32 _repositionTimer = 0;
    int32 _resonanceTimer = 0;
    uint32 _resonanceTeamWanted = 0; // enemy statuses a teammate's Signal is waiting for
    uint32 _resonanceOwnWanted = 0;  // enemy statuses this guardian's own Signal is waiting for
    Position _preRetreatPos;        // guardian position before last retreat
    bool  _retreatPending  = false;
    bool  _hasTauntSpell;
    std::vector<ObjectGuid> _summonedGuids;
};

// ============================================================================
// Addon Message — Full state helpers (defined after data structures)
// ============================================================================

static void SendFullSlotState(Player* player, uint8 slot, GuardianSlotData const& slotData)
{
    CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(slotData.guardianEntry);
    std::string name = cInfo ? cInfo->Name : "Guardian";
    SendGuardianName(player, slot, name);
    SendGuardianArchetype(player, slot, slotData.archetype);
    SendGuardianSpells(player, slot, slotData.spellSlots);
    SendGuardianPower(player, slot, slotData.guardianPowerType);
    SendGuardianEntry(player, slot, slotData.guardianEntry);
    SendGuardianBonuses(player, slot, slotData);
    SendGuardianResonance(player, slot, slotData);
    if (slotData.IsActive())
        SendGuardianGuid(player, slot, slotData.guardianGuid);
}

// RSLOT:<slot>:<signal spell>:<status masks> (see BuildResonanceSlotPayload)
static void SendGuardianResonance(Player* player, uint8 slot, GuardianSlotData const& slotData)
{
    SendCapturedGuardianAddonMessage(player, "RSLOT:" + std::to_string(slot) + ":"
        + BuildResonanceSlotPayload(slotData.spellSlots, MAX_GUARDIAN_SPELLS, slotData.signalSlot));
}

static void SendAllSlotsState(Player* player)
{
    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    for (uint8 i = 0; i < config.maxSlots; ++i)
    {
        if (data->slots[i].IsOccupied())
            SendFullSlotState(player, i, data->slots[i]);
    }
}

// ============================================================================
// Addon Message — Bonus stats
// ============================================================================

static void SendGuardianBonuses(Player* player, uint8 slot, GuardianSlotData const& s)
{
    std::ostringstream ss;
    ss << ADDON_PREFIX << "\tBONUS:" << (uint32)slot
       << ":" << s.bonusStrength
       << ":" << s.bonusAgility
       << ":" << s.bonusIntellect
       << ":" << s.bonusStamina
       << ":" << s.bonusAttackPower
       << ":" << s.bonusSpellPower
       << ":" << s.bonusCritRating
       << ":" << s.bonusDodgeRating
       << ":" << s.bonusParryRating
       << ":" << s.bonusHasteRating
       << ":" << s.bonusHitRating
       << ":" << s.bonusBlockRating
       << ":" << s.bonusBlockValue
       << ":" << s.bonusArmor
       << ":" << std::fixed << std::setprecision(1) << s.bonusWeaponDmg
       << ":" << s.bonusResHoly
       << ":" << s.bonusResFire
       << ":" << s.bonusResNature
       << ":" << s.bonusResFrost
       << ":" << s.bonusResShadow
       << ":" << s.bonusResArcane;
    SendCaptureAddonMessage(player, ss.str());
}

// ============================================================================
// Kill Leech System
// ============================================================================

// Track last leech target per player to prevent double-rolling
static std::unordered_map<uint64, ObjectGuid> s_lastLeechTarget;

static void TryLeechFromKill(Player* owner, Creature* killed)
{
    if (!owner || !killed)
        return;

    // Anti-double-roll: skip if we already processed this kill
    uint64 ownerKey = owner->GetGUID().GetRawValue();
    ObjectGuid killedGuid = killed->GetGUID();
    auto it = s_lastLeechTarget.find(ownerKey);
    if (it != s_lastLeechTarget.end() && it->second == killedGuid)
        return;
    s_lastLeechTarget[ownerKey] = killedGuid;

    CapturedGuardianData* data = owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");

    // Estimate mob's "effective stats" from combat values
    float mobAvgDmg = (killed->GetFloatValue(UNIT_FIELD_MINDAMAGE) +
                       killed->GetFloatValue(UNIT_FIELD_MAXDAMAGE)) / 2.0f;
    uint32 mobMaxHP = killed->GetMaxHealth();
    uint32 mobMaxMana = (killed->getPowerType() == POWER_MANA)
                        ? killed->GetMaxPower(POWER_MANA) : 0;

    int32 mobEffStr = static_cast<int32>(mobAvgDmg / 2.0f);
    int32 mobEffAgi = static_cast<int32>(mobAvgDmg / 3.0f);
    int32 mobEffSta = static_cast<int32>(mobMaxHP / 10);
    int32 mobEffInt = (mobMaxMana > 0) ? static_cast<int32>(mobMaxMana / 15) : 0;

    float leechPct = static_cast<float>(config.leechPct) / 100.0f;

    for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
    {
        GuardianSlotData& s = data->slots[i];
        if (!s.IsActive())
            continue;

        Creature* guardian = ObjectAccessor::GetCreature(*owner, s.guardianGuid);
        if (!guardian || !guardian->IsAlive())
            continue;

        if (urand(1, 100) > config.leechChance)
            continue;

        bool leeched = false;
        std::string msg;

        // Leech STR
        if (s.bonusStrength < mobEffStr)
        {
            int32 gain = std::max(1, static_cast<int32>(std::ceil(mobEffStr * leechPct)));
            s.bonusStrength += gain;
            leeched = true;
            msg += fmt::format("+{} STR", gain);
        }

        // Leech AGI
        if (s.bonusAgility < mobEffAgi)
        {
            int32 gain = std::max(1, static_cast<int32>(std::ceil(mobEffAgi * leechPct)));
            s.bonusAgility += gain;
            leeched = true;
            if (!msg.empty()) msg += ", ";
            msg += fmt::format("+{} AGI", gain);
        }

        // Leech STA
        if (s.bonusStamina < mobEffSta)
        {
            int32 gain = std::max(1, static_cast<int32>(std::ceil(mobEffSta * leechPct)));
            s.bonusStamina += gain;
            // Apply STA change via modifier system so percentage auras stay correct
            uint32 hpGain = static_cast<uint32>(gain * 10);
            guardian->SetStatFlatModifier(UNIT_MOD_HEALTH, TOTAL_VALUE,
                static_cast<float>(GetBonusHealth(s)));
            guardian->UpdateMaxHealth();
            uint32 newMaxHP = guardian->GetMaxHealth();
            guardian->SetHealth(std::min(guardian->GetHealth() + hpGain, newMaxHP));
            leeched = true;
            if (!msg.empty()) msg += ", ";
            msg += fmt::format("+{} STA", gain);
        }

        // Leech INT
        if (mobEffInt > 0 && s.bonusIntellect < mobEffInt)
        {
            int32 gain = std::max(1, static_cast<int32>(std::ceil(mobEffInt * leechPct)));
            s.bonusIntellect += gain;
            // Apply INT change via modifier system so percentage auras stay correct
            if (guardian->getPowerType() == POWER_MANA)
            {
                uint32 manaGain = static_cast<uint32>(gain * 15);
                guardian->SetStatFlatModifier(UNIT_MOD_MANA, TOTAL_VALUE,
                    static_cast<float>(GetBonusMana(s)));
                guardian->UpdateMaxPower(POWER_MANA);
                uint32 newMaxMana = guardian->GetMaxPower(POWER_MANA);
                guardian->SetPower(POWER_MANA,
                    std::min(guardian->GetPower(POWER_MANA) + manaGain, newMaxMana));
            }
            leeched = true;
            if (!msg.empty()) msg += ", ";
            msg += fmt::format("+{} INT", gain);
        }

        if (leeched)
        {
            guardian->CastSpell(guardian, 18499, true);

            ChatHandler(owner->GetSession()).PSendSysMessage(
                "{} leeched: {}", guardian->GetName(), msg);

            SendGuardianBonuses(owner, i, s);
            SaveGuardianSlotToDb(owner, &s, i);
        }
    }
}

// ============================================================================
// Helper Functions
// ============================================================================

// Serialize spell slots to comma-separated string
static std::string SerializeSpells(uint32 const* spells)
{
    std::ostringstream ss;
    for (uint32 i = 0; i < MAX_GUARDIAN_SPELLS; ++i)
    {
        if (i > 0) ss << ",";
        ss << spells[i];
    }
    return ss.str();
}

// Deserialize comma-separated spell IDs into array
static void DeserializeSpells(std::string const& str, uint32* spells)
{
    memset(spells, 0, sizeof(uint32) * MAX_GUARDIAN_SPELLS);
    if (str.empty())
        return;

    std::istringstream iss(str);
    std::string token;
    uint32 i = 0;
    while (std::getline(iss, token, ',') && i < MAX_GUARDIAN_SPELLS)
    {
        spells[i++] = std::strtoul(token.c_str(), nullptr, 10);
    }
}

// Collect a creature's own spells from its template and SmartAI combat scripts.
// Pass a live Creature* to enable difficulty-aware template selection and
// spell ID resolution (e.g. heroic variants); pass nullptr to use the base
// template only (e.g. GM commands where no live creature is available).
static std::vector<uint32> GetDefaultSpells(uint32 creatureEntry, Creature* creature)
{
    std::vector<uint32> defaults;

    CreatureTemplate const* baseCt = sObjectMgr->GetCreatureTemplate(creatureEntry);
    if (!baseCt)
        return defaults;

    CreatureTemplate const* diffCt = creature ? creature->GetCreatureTemplate() : baseCt;

    // Use the difficulty template if it has spells; otherwise fall back to
    // the base template (mirrors Scarbound domination spell-pool logic)
    std::set<uint32> spellSet;
    CreatureTemplate const* spellCt = diffCt;
    bool hasTemplateSpells = false;
    for (uint8 i = 0; i < MAX_CREATURE_SPELLS; ++i)
    {
        if (spellCt->spells[i] != 0)
            hasTemplateSpells = true;
    }
    if (!hasTemplateSpells && baseCt != diffCt)
        spellCt = baseCt;
    for (uint8 i = 0; i < MAX_CREATURE_SPELLS; ++i)
    {
        if (spellCt->spells[i] != 0)
            spellSet.insert(spellCt->spells[i]);
    }

    // Also gather combat spells from SmartAI scripts (base entry only)
    // action_type 11 = SMART_ACTION_CAST, 85 = SMART_ACTION_SELF_CAST
    QueryResult result = WorldDatabase.Query(
        "SELECT DISTINCT action_param1 FROM smart_scripts "
        "WHERE entryorguid = {} AND source_type = 0 "
        "AND action_type IN (11, 85) AND action_param1 != 0",
        creatureEntry);
    if (result)
    {
        do
        {
            uint32 spellId = (*result)[0].Get<uint32>();
            if (sSpellMgr->GetSpellInfo(spellId))
                spellSet.insert(spellId);
        } while (result->NextRow());
    }

    // Resolve to difficulty-appropriate spell IDs
    for (uint32 spellId : spellSet)
    {
        uint32 resolved = creature ? sSpellMgr->GetSpellIdForDifficulty(spellId, creature) : spellId;
        if (sSpellMgr->GetSpellInfo(resolved)
            && std::find(defaults.begin(), defaults.end(), resolved) == defaults.end())
            defaults.push_back(resolved);
    }

    return defaults;
}

// Builds the spell list for a newly captured guardian: spells preserved in the slot
// keep their positions, and the creature's own spells fill the remaining empty slots.
// Default spells that do not fit are reported to the player.
static void BuildCaptureSpells(Player* player, GuardianSlotData const& slotData, uint32 creatureEntry,
    Creature* creature, uint32* spells)
{
    memcpy(spells, slotData.spellSlots, sizeof(uint32) * MAX_GUARDIAN_SPELLS);

    std::vector<uint32> dropped;
    uint32 nextSlot = 0;
    for (uint32 spellId : GetDefaultSpells(creatureEntry, creature))
    {
        if (std::find(spells, spells + MAX_GUARDIAN_SPELLS, spellId) != spells + MAX_GUARDIAN_SPELLS)
            continue;

        while (nextSlot < MAX_GUARDIAN_SPELLS && spells[nextSlot] != 0)
            ++nextSlot;

        if (nextSlot < MAX_GUARDIAN_SPELLS)
            spells[nextSlot++] = spellId;
        else
            dropped.push_back(spellId);
    }

    if (dropped.empty())
        return;

    std::ostringstream ss;
    for (size_t i = 0; i < dropped.size(); ++i)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(dropped[i]);
        if (i)
            ss << ", ";

        ss << (spellInfo ? spellInfo->SpellName[0] : "Unknown") << " (" << dropped[i] << ")";
    }

    ChatHandler(player->GetSession()).PSendSysMessage(
        "|cffff6600[Capture]|r No free spell slots for: {}", ss.str());
}

// ============================================================================
// Database Persistence (per-slot)
// ============================================================================

static void SaveGuardianSlotToDb(Player* player, GuardianSlotData* slotData, uint8 slotIndex)
{
    if (!slotData)
        return;
    // Skip saving if empty AND nothing worth preserving
    if (slotData->guardianEntry == 0 && !slotData->HasPreservedProgress())
        return;

    uint32 ownerGuid = player->GetGUID().GetCounter();
    std::string spellStr = SerializeSpells(slotData->spellSlots);

    auto trans = CharacterDatabase.BeginTransaction();
    trans->Append("DELETE FROM character_guardian WHERE owner = {} AND slot = {}", ownerGuid, slotIndex);
    trans->Append(
        "INSERT INTO character_guardian (owner, entry, level, slot, cur_health, cur_power, power_type, archetype, spells, display_id, equipment_id, power_chosen, ranged_dps, dismissed, "
        "bonus_strength, bonus_agility, bonus_intellect, bonus_stamina, bonus_attack_power, bonus_spell_power, "
        "bonus_crit_rating, bonus_dodge_rating, bonus_parry_rating, bonus_haste_rating, bonus_hit_rating, "
        "bonus_arpen_rating, bonus_expertise_rating, bonus_block_rating, bonus_block_value, bonus_armor, bonus_weapon_dmg, "
        "bonus_res_holy, bonus_res_fire, bonus_res_nature, bonus_res_frost, bonus_res_shadow, bonus_res_arcane, signal_slot, save_time) "
        "VALUES ({}, {}, {}, {}, {}, {}, {}, {}, '{}', {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, UNIX_TIMESTAMP())",
        ownerGuid,
        slotData->guardianEntry,
        slotData->guardianLevel,
        slotIndex,
        slotData->guardianHealth,
        slotData->guardianPower,
        slotData->guardianPowerType,
        slotData->archetype,
        spellStr,
        slotData->displayId,
        slotData->equipmentId,
        slotData->powerChosen ? 1 : 0,
        slotData->rangedDps ? 1 : 0,
        slotData->dismissed ? 1 : 0,
        slotData->bonusStrength,
        slotData->bonusAgility,
        slotData->bonusIntellect,
        slotData->bonusStamina,
        slotData->bonusAttackPower,
        slotData->bonusSpellPower,
        slotData->bonusCritRating,
        slotData->bonusDodgeRating,
        slotData->bonusParryRating,
        slotData->bonusHasteRating,
        slotData->bonusHitRating,
        slotData->bonusArmorPenRating,
        slotData->bonusExpertiseRating,
        slotData->bonusBlockRating,
        slotData->bonusBlockValue,
        slotData->bonusArmor,
        slotData->bonusWeaponDmg,
        slotData->bonusResHoly,
        slotData->bonusResFire,
        slotData->bonusResNature,
        slotData->bonusResFrost,
        slotData->bonusResShadow,
        slotData->bonusResArcane,
        slotData->signalSlot
    );
    CharacterDatabase.CommitTransaction(trans);
    slotData->savedToDb = true;
}

static void SaveAllGuardiansToDb(Player* player)
{
    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
    {
        if (data->slots[i].IsOccupied())
            SaveGuardianSlotToDb(player, &data->slots[i], i);
    }
}

static void LoadGuardiansFromDb(Player* player)
{
    uint32 ownerGuid = player->GetGUID().GetCounter();

    QueryResult result = CharacterDatabase.Query(
        "SELECT slot, entry, level, cur_health, cur_power, power_type, archetype, spells, display_id, equipment_id, power_chosen, ranged_dps, dismissed, "
        "bonus_strength, bonus_agility, bonus_intellect, bonus_stamina, bonus_attack_power, bonus_spell_power, "
        "bonus_crit_rating, bonus_dodge_rating, bonus_parry_rating, bonus_haste_rating, bonus_hit_rating, "
        "bonus_arpen_rating, bonus_expertise_rating, bonus_block_rating, bonus_block_value, bonus_armor, bonus_weapon_dmg, "
        "bonus_res_holy, bonus_res_fire, bonus_res_nature, bonus_res_frost, bonus_res_shadow, bonus_res_arcane, signal_slot "
        "FROM character_guardian WHERE owner = {}",
        ownerGuid
    );

    if (!result)
        return;

    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");

    do
    {
        Field* fields = result->Fetch();
        uint8 slot = fields[0].Get<uint8>();
        if (slot >= MAX_GUARDIAN_SLOTS)
            continue;

        GuardianSlotData& s = data->slots[slot];
        s.guardianEntry     = fields[1].Get<uint32>();
        s.guardianLevel     = fields[2].Get<uint8>();
        s.guardianHealth    = fields[3].Get<uint32>();
        s.guardianPower     = fields[4].Get<uint32>();
        s.guardianPowerType = fields[5].Get<uint8>();
        s.archetype         = fields[6].Get<uint8>();
        DeserializeSpells(fields[7].Get<std::string>(), s.spellSlots);
        s.displayId         = fields[8].Get<uint32>();
        s.equipmentId       = fields[9].Get<int8>();
        s.powerChosen       = fields[10].Get<uint8>() != 0;
        s.rangedDps         = fields[11].Get<uint8>() != 0;
        s.dismissed         = fields[12].Get<uint8>() != 0;
        s.bonusStrength     = fields[13].Get<int32>();
        s.bonusAgility      = fields[14].Get<int32>();
        s.bonusIntellect    = fields[15].Get<int32>();
        s.bonusStamina      = fields[16].Get<int32>();
        s.bonusAttackPower  = fields[17].Get<int32>();
        s.bonusSpellPower   = fields[18].Get<int32>();
        s.bonusCritRating   = fields[19].Get<int32>();
        s.bonusDodgeRating  = fields[20].Get<int32>();
        s.bonusParryRating  = fields[21].Get<int32>();
        s.bonusHasteRating  = fields[22].Get<int32>();
        s.bonusHitRating    = fields[23].Get<int32>();
        s.bonusArmorPenRating  = fields[24].Get<int32>();
        s.bonusExpertiseRating = fields[25].Get<int32>();
        s.bonusBlockRating  = fields[26].Get<int32>();
        s.bonusBlockValue   = fields[27].Get<int32>();
        s.bonusArmor        = fields[28].Get<uint32>();
        s.bonusWeaponDmg    = fields[29].Get<float>();
        s.bonusResHoly      = fields[30].Get<int32>();
        s.bonusResFire      = fields[31].Get<int32>();
        s.bonusResNature    = fields[32].Get<int32>();
        s.bonusResFrost     = fields[33].Get<int32>();
        s.bonusResShadow    = fields[34].Get<int32>();
        s.bonusResArcane    = fields[35].Get<int32>();
        s.signalSlot        = fields[36].Get<uint8>();
        if (s.signalSlot >= MAX_GUARDIAN_SPELLS)
            s.signalSlot = GUARDIAN_NO_SIGNAL_SLOT;

        s.savedToDb         = true;
    }
    while (result->NextRow());
}

static void DeleteGuardianSlotFromDb(Player* player, uint8 slotIndex)
{
    uint32 ownerGuid = player->GetGUID().GetCounter();
    CharacterDatabase.Execute("DELETE FROM character_guardian WHERE owner = {} AND slot = {}", ownerGuid, slotIndex);
}

// ============================================================================
// Dismiss / Snapshot Helpers
// ============================================================================

static void SnapshotGuardianSlot(Player* player, uint8 slotIndex)
{
    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    GuardianSlotData& s = data->slots[slotIndex];

    if (!s.IsActive())
        return;

    Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid);
    if (!guardian)
        return;

    s.guardianEntry     = guardian->GetEntry();
    s.guardianLevel     = guardian->GetLevel();
    s.guardianHealth    = guardian->GetHealth();
    s.guardianPowerType = guardian->getPowerType();
    s.guardianPower     = guardian->GetPower(Powers(s.guardianPowerType));

    if (CapturedGuardianAI* ai = dynamic_cast<CapturedGuardianAI*>(guardian->AI()))
        memcpy(s.spellSlots, ai->GetSpells(), sizeof(s.spellSlots));
}

// Forward declaration (defined below after helper functions)
static TempSummon* SummonCapturedGuardian(Player* player, uint32 entry, uint8 level, uint8 archetype,
    uint32* spells, uint8 slotIndex, uint32 displayId = 0, int8 equipmentId = 0, uint8 powerType = 0, bool powerChosen = false, bool rangedDps = false);

// Summon a guardian from a stored slot. Syncs level, restores HP/power, updates state.
// Returns the summoned creature, or nullptr on failure.
static TempSummon* SummonGuardianSlot(Player* player, uint8 slotIndex, bool save = true)
{
    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    GuardianSlotData& s = data->slots[slotIndex];

    if (!s.IsOccupied() || s.IsActive())
        return nullptr;

    s.guardianLevel = player->GetLevel();

    TempSummon* guardian = SummonCapturedGuardian(player, s.guardianEntry, s.guardianLevel,
        s.archetype, s.spellSlots, slotIndex, s.displayId, s.equipmentId, s.guardianPowerType, s.powerChosen, s.rangedDps);
    if (!guardian)
        return nullptr;

    if (s.guardianHealth > 0 && s.guardianHealth <= guardian->GetMaxHealth())
        guardian->SetHealth(s.guardianHealth);
    if (s.powerChosen && s.guardianPower > 0)
        guardian->SetPower(Powers(s.guardianPowerType), s.guardianPower);

    s.guardianGuid = guardian->GetGUID();
    s.dismissed = false;

    if (save)
        SaveGuardianSlotToDb(player, &s, slotIndex);

    SendFullSlotState(player, slotIndex, s);

    return guardian;
}

// Full dismiss: snapshot, despawn, mark dismissed, save, notify addon.
// If save=false, caller is responsible for saving (e.g. bulk save on logout).
static void DismissGuardianSlot(Player* player, uint8 slotIndex, bool save = true)
{
    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    GuardianSlotData& s = data->slots[slotIndex];

    if (!s.IsActive())
        return;

    SnapshotGuardianSlot(player, slotIndex);

    if (Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid))
        guardian->DespawnOrUnsummon();

    s.guardianGuid.Clear();
    s.dismissed = true;

    if (save)
        SaveGuardianSlotToDb(player, &s, slotIndex);

    SendGuardianDismiss(player, slotIndex);
}

static void DismissAllGuardians(Player* player, bool save = true)
{
    for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
        DismissGuardianSlot(player, i, save);
}

// ============================================================================
// Capture Validation
// ============================================================================

static bool CanCaptureCreature(Player* player, Creature* target, std::string& error)
{
    if (!target)
    {
        error = "No target selected.";
        return false;
    }

    if (!target->IsAlive())
    {
        error = "Target must be alive.";
        return false;
    }

    if (target->IsPet() || target->IsGuardian() || target->IsSummon())
    {
        error = "Cannot capture pets, guardians, or summons.";
        return false;
    }

    if (target->IsPlayer())
    {
        error = "Cannot capture players.";
        return false;
    }

    CreatureTemplate const* cInfo = target->GetCreatureTemplate();
    if (!cInfo)
    {
        error = "Invalid creature.";
        return false;
    }

    if (cInfo->type == CREATURE_TYPE_CRITTER)
    {
        error = "Cannot capture critters.";
        return false;
    }

    if (cInfo->rank == CREATURE_ELITE_WORLDBOSS)
    {
        if (!config.allowBoss)
        {
            error = "Cannot capture boss creatures.";
            return false;
        }
    }
    else if (cInfo->rank == CREATURE_ELITE_ELITE || cInfo->rank == CREATURE_ELITE_RAREELITE)
    {
        if (!config.allowElite)
        {
            error = "Cannot capture elite creatures.";
            return false;
        }
    }

    if (cInfo->rank == CREATURE_ELITE_RARE && !config.allowRare)
    {
        error = "Cannot capture rare creatures.";
        return false;
    }

    if (target->GetLevel() < config.minCreatureLevel)
    {
        error = "Creature level is too low.";
        return false;
    }

    // Bosses are exempt from the level-diff cap: their stored DB level is often
    // artificially high (e.g. city leaders set to 93 to be unkillable) and bears
    // no relation to their intended difficulty.
    bool isBossRank = (cInfo->rank == CREATURE_ELITE_WORLDBOSS);
    if (!isBossRank || !config.allowBoss)
    {
        int32 levelDiff = static_cast<int32>(target->GetLevel()) - static_cast<int32>(player->GetLevel());
        if (levelDiff > config.maxLevelDiff)
        {
            error = "Creature level is too high for you to capture.";
            return false;
        }
    }

    // Skip the combat check for friendly targets — they never attack the player
    // so GetVictim() != player would always be true for them.
    if (!player->IsFriendlyTo(target) && target->IsInCombat() && target->GetVictim() != player)
    {
        error = "Creature is in combat with someone else.";
        return false;
    }

    if (!player->IsWithinDistInMap(target, 30.0f))
    {
        error = "Target is too far away.";
        return false;
    }

    return true;
}

// ============================================================================
// Summon Guardian (slot-aware)
// ============================================================================

static TempSummon* SummonCapturedGuardian(Player* player, uint32 entry, uint8 level, uint8 archetype,
    uint32* spells, uint8 slotIndex, uint32 displayId, int8 equipmentId, uint8 powerType, bool powerChosen, bool rangedDps)
{
    float angle = GUARDIAN_FOLLOW_ANGLES[slotIndex % MAX_GUARDIAN_SLOTS];

    float x, y, z;
    player->GetClosePoint(x, y, z, player->GetCombatReach(), GUARDIAN_FOLLOW_DIST, angle);

    uint32 duration = config.guardianDuration > 0 ? config.guardianDuration * IN_MILLISECONDS : 0;

    Map* map = player->FindMap();
    if (!map)
        return nullptr;

    // Manually create the TempSummon so we can set the level and all
    // properties BEFORE AddToMap.  This way the client's first CREATE
    // packet already contains the correct level — no UPDATE packet with
    // a level change means no level-up "ding" effect.
    TempSummon* guardian = new TempSummon(nullptr, player->GetGUID());

    Position pos(x, y, z, player->GetOrientation());
    if (!guardian->Create(map->GenerateLowGuid<HighGuid::Unit>(), map,
            player->GetPhaseMask(), entry, 0, x, y, z, player->GetOrientation()))
    {
        delete guardian;
        return nullptr;
    }

    guardian->SetHomePosition(pos);
    guardian->InitStats(duration);
    guardian->SetTempSummonType(TEMPSUMMON_MANUAL_DESPAWN);

    // --- Set all properties before the creature enters the world ---
    guardian->SetOwnerGUID(player->GetGUID());
    guardian->SetCreatorGUID(player->GetGUID());
    guardian->SetFaction(player->GetFaction());
    guardian->SetLevel(level);

    guardian->RemoveUnitFlag(UNIT_FLAG_IMMUNE_TO_NPC | UNIT_FLAG_IMMUNE_TO_PC | UNIT_FLAG_NOT_ATTACKABLE_1);
    guardian->SetFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_PLAYER_CONTROLLED);
    guardian->SetFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_GOSSIP);
    guardian->SetReactState(REACT_DEFENSIVE);

    if (config.healthPct != 100)
    {
        uint32 newHealth = guardian->GetMaxHealth() * config.healthPct / 100;
        guardian->SetMaxHealth(newHealth);
        guardian->SetHealth(newHealth);
    }

    if (powerChosen)
    {
        Powers pType = Powers(powerType);
        guardian->setPowerType(pType);
        uint32 maxPower = CalculateMaxPower(pType, level);
        if (pType == POWER_MANA)
        {
            guardian->SetCreateMana(CalculateBaseMana(level));
            // Creature::UpdateMaxPower uses GetTotalAuraModValue (BASE_VALUE*BASE_PCT +
            // TOTAL_VALUE*TOTAL_PCT) and does not add GetCreateMana(). Store the base max
            // in BASE_VALUE so subsequent UpdateMaxPower calls (e.g. bonus mana) include it.
            guardian->SetStatFlatModifier(UNIT_MOD_MANA, BASE_VALUE, static_cast<float>(maxPower));
            guardian->UpdateMaxPower(POWER_MANA);
            guardian->SetPower(POWER_MANA, guardian->GetMaxPower(POWER_MANA));
        }
        else
        {
            guardian->SetMaxPower(pType, maxPower);
            guardian->SetPower(pType, pType == POWER_RAGE ? 0 : maxPower);
        }
    }

    if (displayId != 0)
        guardian->SetDisplayId(displayId);

    if (equipmentId > 0)
        guardian->LoadEquipment(equipmentId, true);

    // Apply on-summon bonus stats (damage/crit/dodge/parry are handled by UnitScript hooks)
    CapturedGuardianData* bonusData = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    if (slotIndex < MAX_GUARDIAN_SLOTS)
    {
        GuardianSlotData& slot = bonusData->slots[slotIndex];

        // HP from STA — register via modifier system so percentage auras
        // (e.g. SPELL_AURA_MOD_INCREASE_HEALTH_PERCENT) recalculate correctly
        uint32 bonusHP = GetBonusHealth(slot);
        if (bonusHP > 0)
        {
            guardian->SetStatFlatModifier(UNIT_MOD_HEALTH, TOTAL_VALUE, static_cast<float>(bonusHP));
            guardian->UpdateMaxHealth();
            guardian->SetHealth(guardian->GetMaxHealth());
        }

        // Mana from INT — same reasoning
        uint32 bonusMana = GetBonusMana(slot);
        if (bonusMana > 0 && guardian->getPowerType() == POWER_MANA)
        {
            guardian->SetStatFlatModifier(UNIT_MOD_MANA, TOTAL_VALUE, static_cast<float>(bonusMana));
            guardian->UpdateMaxPower(POWER_MANA);
            guardian->SetPower(POWER_MANA, guardian->GetMaxPower(POWER_MANA));
        }

        // Armor
        if (slot.bonusArmor > 0)
            guardian->SetArmor(guardian->GetArmor() + slot.bonusArmor);

        // Haste from rating
        float hastePct = GetBonusHastePct(slot);
        if (hastePct > 0.0f)
        {
            guardian->ApplyAttackTimePercentMod(BASE_ATTACK, hastePct, true);
            guardian->ApplyCastTimePercentMod(hastePct, true);
        }

        // Resistances
        if (slot.bonusResHoly > 0)
            guardian->SetResistance(SPELL_SCHOOL_HOLY,
                static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_HOLY)) + slot.bonusResHoly);
        if (slot.bonusResFire > 0)
            guardian->SetResistance(SPELL_SCHOOL_FIRE,
                static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_FIRE)) + slot.bonusResFire);
        if (slot.bonusResNature > 0)
            guardian->SetResistance(SPELL_SCHOOL_NATURE,
                static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_NATURE)) + slot.bonusResNature);
        if (slot.bonusResFrost > 0)
            guardian->SetResistance(SPELL_SCHOOL_FROST,
                static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_FROST)) + slot.bonusResFrost);
        if (slot.bonusResShadow > 0)
            guardian->SetResistance(SPELL_SCHOOL_SHADOW,
                static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_SHADOW)) + slot.bonusResShadow);
        if (slot.bonusResArcane > 0)
            guardian->SetResistance(SPELL_SCHOOL_ARCANE,
                static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_ARCANE)) + slot.bonusResArcane);
    }

    // --- Now add to the world — the CREATE packet has all correct values ---
    if (!map->AddToMap(guardian->ToCreature(), true))
    {
        delete guardian;
        return nullptr;
    }

    guardian->InitSummon();

    // Clear any inherited threat/combat state from the creature template
    guardian->GetThreatMgr().ClearAllThreat();
    guardian->CombatStop(true);
    guardian->GetMotionMaster()->Clear();
    guardian->GetMotionMaster()->MoveFollow(player, GUARDIAN_FOLLOW_DIST, angle);

    // Install archetype-driven AI
    guardian->SetAI(new CapturedGuardianAI(guardian, archetype, spells, slotIndex, rangedDps));

    return guardian;
}

// ============================================================================
// Item Feeding — Extract bonus stats from equipment at 50%
// ============================================================================

static void ExtractEquipSpellBonuses(ItemTemplate const* item, GuardianSlotData& s)
{
    for (uint8 sp = 0; sp < MAX_ITEM_PROTO_SPELLS; ++sp)
    {
        if (item->Spells[sp].SpellId <= 0)
            continue;
        if (item->Spells[sp].SpellTrigger != ITEM_SPELLTRIGGER_ON_EQUIP)
            continue;

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(item->Spells[sp].SpellId);
        if (!spellInfo)
            continue;

        for (uint8 eff = 0; eff < MAX_SPELL_EFFECTS; ++eff)
        {
            int32 bp = (spellInfo->Effects[eff].BasePoints + 1) / 2;
            if (bp <= 0)
                continue;

            switch (spellInfo->Effects[eff].ApplyAuraName)
            {
                case SPELL_AURA_MOD_STAT:
                {
                    int32 misc = spellInfo->Effects[eff].MiscValue;
                    if (misc == 0)       s.bonusStrength  += bp;
                    else if (misc == 1)  s.bonusAgility   += bp;
                    else if (misc == 2)  s.bonusStamina   += bp;
                    else if (misc == 3)  s.bonusIntellect += bp;
                    else if (misc == -1) // all stats
                    {
                        s.bonusStrength  += bp;
                        s.bonusAgility   += bp;
                        s.bonusStamina   += bp;
                        s.bonusIntellect += bp;
                    }
                    break;
                }
                case SPELL_AURA_MOD_ATTACK_POWER:
                    s.bonusAttackPower += bp;
                    break;
                case SPELL_AURA_MOD_DAMAGE_DONE:
                {
                    // Non-physical schools = spell power
                    int32 schoolMask = spellInfo->Effects[eff].MiscValue;
                    if (schoolMask & ~SPELL_SCHOOL_MASK_NORMAL)
                        s.bonusSpellPower += bp;
                    break;
                }
                case SPELL_AURA_MOD_RATING:
                {
                    int32 ratingMask = spellInfo->Effects[eff].MiscValue;
                    if (ratingMask & (1 << CR_DODGE))
                        s.bonusDodgeRating += bp;
                    if (ratingMask & (1 << CR_PARRY))
                        s.bonusParryRating += bp;
                    if (ratingMask & (1 << CR_HIT_MELEE))
                        s.bonusHitRating += bp;
                    if (ratingMask & (1 << CR_CRIT_MELEE))
                        s.bonusCritRating += bp;
                    if (ratingMask & (1 << CR_HASTE_MELEE))
                        s.bonusHasteRating += bp;
                    if (ratingMask & (1 << CR_EXPERTISE))
                        s.bonusExpertiseRating += bp;
                    if (ratingMask & (1 << CR_ARMOR_PENETRATION))
                        s.bonusArmorPenRating += bp;
                    if (ratingMask & (1 << CR_BLOCK))
                        s.bonusBlockRating += bp;
                    break;
                }
                case SPELL_AURA_MOD_SHIELD_BLOCKVALUE:
                    s.bonusBlockValue += bp;
                    break;
                case SPELL_AURA_MOD_RESISTANCE:
                {
                    int32 schoolMask = spellInfo->Effects[eff].MiscValue;
                    if (schoolMask & SPELL_SCHOOL_MASK_HOLY)   s.bonusResHoly   += bp;
                    if (schoolMask & SPELL_SCHOOL_MASK_FIRE)   s.bonusResFire   += bp;
                    if (schoolMask & SPELL_SCHOOL_MASK_NATURE) s.bonusResNature += bp;
                    if (schoolMask & SPELL_SCHOOL_MASK_FROST)  s.bonusResFrost  += bp;
                    if (schoolMask & SPELL_SCHOOL_MASK_SHADOW) s.bonusResShadow += bp;
                    if (schoolMask & SPELL_SCHOOL_MASK_ARCANE) s.bonusResArcane += bp;
                    break;
                }
                default:
                    break;
            }
        }
    }
}

static void ExtractItemBonuses(ItemTemplate const* item, GuardianSlotData& s)
{
    // Armor at 50%
    s.bonusArmor += item->Armor / 2;

    // Stat array — map to proper WoW stat accumulators at 50%
    for (uint32 i = 0; i < MAX_ITEM_PROTO_STATS; ++i)
    {
        int32 val = item->ItemStat[i].ItemStatValue;
        if (val <= 0)
            continue;

        int32 half = val / 2;

        switch (item->ItemStat[i].ItemStatType)
        {
            case ITEM_MOD_STRENGTH:
                s.bonusStrength += half;
                break;
            case ITEM_MOD_AGILITY:
                s.bonusAgility += half;
                break;
            case ITEM_MOD_INTELLECT:
                s.bonusIntellect += half;
                break;
            case ITEM_MOD_STAMINA:
                s.bonusStamina += half;
                break;
            case ITEM_MOD_HEALTH:
                s.bonusStamina += half / 10; // convert to STA equivalent
                break;
            case ITEM_MOD_MANA:
                s.bonusIntellect += half / 15; // convert to INT equivalent
                break;
            case ITEM_MOD_ATTACK_POWER:
            case ITEM_MOD_RANGED_ATTACK_POWER:
                s.bonusAttackPower += half;
                break;
            case ITEM_MOD_SPELL_POWER:
            case ITEM_MOD_SPELL_HEALING_DONE:
            case ITEM_MOD_SPELL_DAMAGE_DONE:
                s.bonusSpellPower += half;
                break;
            case ITEM_MOD_CRIT_RATING:
            case ITEM_MOD_CRIT_MELEE_RATING:
            case ITEM_MOD_CRIT_RANGED_RATING:
            case ITEM_MOD_CRIT_SPELL_RATING:
                s.bonusCritRating += half;
                break;
            case ITEM_MOD_DODGE_RATING:
                s.bonusDodgeRating += half;
                break;
            case ITEM_MOD_PARRY_RATING:
                s.bonusParryRating += half;
                break;
            case ITEM_MOD_HASTE_RATING:
            case ITEM_MOD_HASTE_MELEE_RATING:
            case ITEM_MOD_HASTE_RANGED_RATING:
            case ITEM_MOD_HASTE_SPELL_RATING:
                s.bonusHasteRating += half;
                break;
            case ITEM_MOD_HIT_RATING:
            case ITEM_MOD_HIT_MELEE_RATING:
            case ITEM_MOD_HIT_RANGED_RATING:
            case ITEM_MOD_HIT_SPELL_RATING:
                s.bonusHitRating += half;
                break;
            case ITEM_MOD_ARMOR_PENETRATION_RATING:
                s.bonusArmorPenRating += half;
                break;
            case ITEM_MOD_EXPERTISE_RATING:
                s.bonusExpertiseRating += half;
                break;
            case ITEM_MOD_BLOCK_RATING:
                s.bonusBlockRating += half;
                break;
            case ITEM_MOD_BLOCK_VALUE:
                s.bonusBlockValue += half;
                break;
            default:
                break;
        }
    }

    // Shield Block value (the Block field on shields) at 50%
    if (item->Block > 0)
        s.bonusBlockValue += item->Block / 2;

    // Resistances at 50%
    s.bonusResHoly   += item->HolyRes / 2;
    s.bonusResFire   += item->FireRes / 2;
    s.bonusResNature += item->NatureRes / 2;
    s.bonusResFrost  += item->FrostRes / 2;
    s.bonusResShadow += item->ShadowRes / 2;
    s.bonusResArcane += item->ArcaneRes / 2;

    // Weapon damage at 50%
    if (item->Class == ITEM_CLASS_WEAPON)
    {
        float avgDmg = 0;
        for (uint8 d = 0; d < MAX_ITEM_PROTO_DAMAGES; ++d)
            avgDmg += (item->Damage[d].DamageMin + item->Damage[d].DamageMax) / 2.0f;
        s.bonusWeaponDmg += avgDmg * 0.5f;
    }

    // Extract on-equip spell bonuses (e.g. trinkets, set bonuses)
    ExtractEquipSpellBonuses(item, s);
}

// Extract stats from a single enchantment entry (used for random suffixes/properties)
static void ApplyEnchantStatToSlot(uint32 statType, int32 amount,
                                   GuardianSlotData& s)
{
    int32 half = amount / 2;
    if (half <= 0)
        return;

    switch (statType)
    {
        case ITEM_MOD_STRENGTH:       s.bonusStrength += half;    break;
        case ITEM_MOD_AGILITY:        s.bonusAgility += half;     break;
        case ITEM_MOD_INTELLECT:      s.bonusIntellect += half;   break;
        case ITEM_MOD_STAMINA:        s.bonusStamina += half;     break;
        case ITEM_MOD_HEALTH:         s.bonusStamina += half / 10; break;
        case ITEM_MOD_MANA:           s.bonusIntellect += half / 15; break;
        case ITEM_MOD_ATTACK_POWER:
        case ITEM_MOD_RANGED_ATTACK_POWER:
            s.bonusAttackPower += half; break;
        case ITEM_MOD_SPELL_POWER:
        case ITEM_MOD_SPELL_HEALING_DONE:
        case ITEM_MOD_SPELL_DAMAGE_DONE:
            s.bonusSpellPower += half; break;
        case ITEM_MOD_CRIT_RATING:
        case ITEM_MOD_CRIT_MELEE_RATING:
        case ITEM_MOD_CRIT_RANGED_RATING:
        case ITEM_MOD_CRIT_SPELL_RATING:
            s.bonusCritRating += half; break;
        case ITEM_MOD_DODGE_RATING:   s.bonusDodgeRating += half;   break;
        case ITEM_MOD_PARRY_RATING:   s.bonusParryRating += half;   break;
        case ITEM_MOD_HASTE_RATING:
        case ITEM_MOD_HASTE_MELEE_RATING:
        case ITEM_MOD_HASTE_RANGED_RATING:
        case ITEM_MOD_HASTE_SPELL_RATING:
            s.bonusHasteRating += half; break;
        case ITEM_MOD_HIT_RATING:
        case ITEM_MOD_HIT_MELEE_RATING:
        case ITEM_MOD_HIT_RANGED_RATING:
        case ITEM_MOD_HIT_SPELL_RATING:
            s.bonusHitRating += half; break;
        case ITEM_MOD_ARMOR_PENETRATION_RATING:
            s.bonusArmorPenRating += half; break;
        case ITEM_MOD_EXPERTISE_RATING:
            s.bonusExpertiseRating += half; break;
        case ITEM_MOD_BLOCK_RATING:   s.bonusBlockRating += half;   break;
        case ITEM_MOD_BLOCK_VALUE:    s.bonusBlockValue += half;    break;
        default: break;
    }
}

// Extract bonuses from random suffixes/properties on an actual item instance
static void ExtractRandomEnchantBonuses(Item const* item,
                                        GuardianSlotData& s)
{
    if (!item)
        return;

    int32 randomPropId = item->GetItemRandomPropertyId();
    if (randomPropId == 0)
        return;

    for (uint32 slot = PROP_ENCHANTMENT_SLOT_0;
         slot <= PROP_ENCHANTMENT_SLOT_4; ++slot)
    {
        uint32 enchantId = item->GetEnchantmentId(
            static_cast<EnchantmentSlot>(slot));
        if (!enchantId)
            continue;

        SpellItemEnchantmentEntry const* enchant =
            sSpellItemEnchantmentStore.LookupEntry(enchantId);
        if (!enchant)
            continue;

        for (uint8 e = 0; e < MAX_SPELL_ITEM_ENCHANTMENT_EFFECTS; ++e)
        {
            uint32 type = enchant->type[e];
            uint32 amount = enchant->amount[e];

            // For random suffixes, the amount stored in the enchantment
            // is zero — compute it from AllocationPct * SuffixFactor
            if (randomPropId < 0 && amount == 0)
            {
                ItemRandomSuffixEntry const* suffixEntry =
                    sItemRandomSuffixStore.LookupEntry(
                        static_cast<uint32>(-randomPropId));
                if (suffixEntry)
                {
                    for (int k = 0; k < MAX_ITEM_ENCHANTMENT_EFFECTS;
                         ++k)
                    {
                        if (suffixEntry->Enchantment[k] == enchantId)
                        {
                            amount = (suffixEntry->AllocationPct[k]
                                * item->GetItemSuffixFactor()) / 10000;
                            break;
                        }
                    }
                }
            }

            if (amount == 0)
                continue;

            switch (type)
            {
                case ITEM_ENCHANTMENT_TYPE_STAT:
                    // spellid field holds the ITEM_MOD_* stat type
                    ApplyEnchantStatToSlot(
                        enchant->spellid[e], amount, s);
                    break;
                case ITEM_ENCHANTMENT_TYPE_RESISTANCE:
                    // spellid field holds SpellSchools index
                    switch (enchant->spellid[e])
                    {
                        case SPELL_SCHOOL_HOLY:
                            s.bonusResHoly += amount / 2; break;
                        case SPELL_SCHOOL_FIRE:
                            s.bonusResFire += amount / 2; break;
                        case SPELL_SCHOOL_NATURE:
                            s.bonusResNature += amount / 2; break;
                        case SPELL_SCHOOL_FROST:
                            s.bonusResFrost += amount / 2; break;
                        case SPELL_SCHOOL_SHADOW:
                            s.bonusResShadow += amount / 2; break;
                        case SPELL_SCHOOL_ARCANE:
                            s.bonusResArcane += amount / 2; break;
                        default: break;
                    }
                    break;
                case ITEM_ENCHANTMENT_TYPE_DAMAGE:
                    s.bonusWeaponDmg += amount * 0.5f;
                    break;
                default:
                    break;
            }
        }
    }
}

// Overload: extract bonuses from an actual item instance
// (includes base template stats + random suffix/property stats)
static void ExtractItemBonuses(Item const* item, GuardianSlotData& s)
{
    if (!item)
        return;
    ExtractItemBonuses(item->GetTemplate(), s);
    ExtractRandomEnchantBonuses(item, s);
}

// ============================================================================
// Target-based slot resolution helper (for commands)
// ============================================================================

static int8 FindTargetedGuardianSlot(Player* player, CapturedGuardianData* data)
{
    Unit* selected = player->GetSelectedUnit();
    if (!selected || !selected->IsCreature())
        return -1;

    return data->FindSlotByGuid(selected->GetGUID());
}

// ============================================================================
// Shared capture completion logic (called from AuraScript on channel expire)
// ============================================================================

static void DoCapture(Player* player, Creature* target, uint8 slotIndex)
{
    uint32 entry               = target->GetEntry();
    uint8  level               = player->GetLevel();
    std::string name           = target->GetName();
    uint32 capturedDisplayId   = target->GetDisplayId();
    int8   capturedEquipmentId = static_cast<int8>(target->GetCurrentEquipmentId());
    uint8  capturedPowerType   = target->getPowerType();

    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    GuardianSlotData& s = data->slots[slotIndex];
    uint32 spells[MAX_GUARDIAN_SPELLS];
    BuildCaptureSpells(player, s, entry, target, spells);

    target->DespawnOrUnsummon();

    TempSummon* guardian = SummonCapturedGuardian(player, entry, level, ARCHETYPE_DPS, spells,
        slotIndex, capturedDisplayId, capturedEquipmentId, capturedPowerType);
    if (!guardian)
    {
        ChatHandler(player->GetSession()).PSendSysMessage("|cffff0000[Capture]|r Failed to summon guardian.");
        return;
    }

    s.guardianGuid      = guardian->GetGUID();
    s.guardianEntry     = entry;
    s.guardianLevel     = level;
    s.guardianHealth    = guardian->GetHealth();
    s.guardianPowerType = guardian->getPowerType();
    s.guardianPower     = guardian->GetPower(Powers(s.guardianPowerType));
    s.archetype         = ARCHETYPE_DPS;
    s.displayId         = capturedDisplayId;
    s.equipmentId       = capturedEquipmentId;
    memcpy(s.spellSlots, spells, sizeof(spells));

    SaveGuardianSlotToDb(player, &s, slotIndex);
    ChatHandler(player->GetSession()).PSendSysMessage(
        "|cff00ff00[Capture]|r {} captured in slot {}!", name, slotIndex + 1);
    SendFullSlotState(player, slotIndex, s);
}

// ============================================================================
// Shared channel initiation (used by both .capture command and Tesseract)
// ============================================================================

static bool StartCaptureChannel(Player* player, Creature* target, uint8 slotIndex,
    std::function<void(std::string const&)> sendMsg)
{
    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    data->pendingCaptureTarget = target->GetGUID();
    data->pendingCaptureSlot   = slotIndex;

    target->SetReactState(REACT_AGGRESSIVE);
    target->AddThreat(player, 9999.0f);
    target->AI()->AttackStart(player);

    Aura* channelAura = player->AddAura(1515, target);
    if (!channelAura)
    {
        data->pendingCaptureTarget = ObjectGuid::Empty;
        sendMsg("Failed to start capture channel.");
        return false;
    }
    channelAura->SetDuration(10000);
    channelAura->SetMaxDuration(10000);

    sendMsg("|cff00ff00[Capture]|r Channeling — survive 10 seconds!");
    return true;
}

// ============================================================================
// Command Script
// ============================================================================

using namespace Acore::ChatCommands;

class CreatureCaptureCommandScript : public CommandScript
{
public:
    CreatureCaptureCommandScript() : CommandScript("CreatureCaptureCommandScript") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable captureCommandTable =
        {
            { "",           HandleCaptureCommand,        SEC_PLAYER,        Console::No },
            { "dismiss",    HandleDismissCommand,        SEC_PLAYER,        Console::No },
            { "info",       HandleInfoCommand,           SEC_PLAYER,        Console::No },
            { "spawn",      HandleSpawnCommand,          SEC_GAMEMASTER,    Console::No },
            { "teach",      HandleTeachCommand,          SEC_PLAYER,        Console::No },
            { "unlearn",    HandleUnlearnCommand,        SEC_PLAYER,        Console::No },
            { "swap",       HandleSwapCommand,           SEC_PLAYER,        Console::No },
            { "feed",       HandleFeedCommand,           SEC_PLAYER,        Console::No },
            { "feedpreview", HandleFeedPreviewCommand,   SEC_PLAYER,        Console::No },
            { "resonance",  HandleResonanceDebugCommand, SEC_PLAYER,        Console::No },
            { "signal",     HandleResonanceSignalCommand, SEC_PLAYER,       Console::No },
            { "fire",       HandleResonanceFireCommand,   SEC_PLAYER,       Console::No },
        };

        static ChatCommandTable commandTable =
        {
            { "capture", captureCommandTable },
        };

        return commandTable;
    }

    static bool HandleCaptureCommand(ChatHandler* handler, Optional<PlayerIdentifier> /*target*/)
    {
        if (!config.enabled)
        {
            handler->PSendSysMessage("Creature capture is disabled.");
            return true;
        }

        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        Creature* target = handler->getSelectedCreature();
        std::string error;

        if (!CanCaptureCreature(player, target, error))
        {
            handler->PSendSysMessage("Cannot capture: {}", error);
            return true;
        }

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 emptySlot = data->FindEmptySlot();
        if (emptySlot < 0)
        {
            handler->PSendSysMessage("All guardian slots are full. Release a guardian first.");
            return true;
        }

        StartCaptureChannel(player, target, static_cast<uint8>(emptySlot),
            [&](std::string const& msg) { handler->PSendSysMessage("{}", msg); });
        return true;
    }

    static bool HandleSpawnCommand(ChatHandler* handler, uint32 creatureEntry)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(creatureEntry);
        if (!cInfo)
        {
            handler->PSendSysMessage("Creature entry {} does not exist.", creatureEntry);
            return true;
        }

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 emptySlot = data->FindEmptySlot();
        if (emptySlot < 0)
        {
            handler->PSendSysMessage("All guardian slots are full. Release a guardian first.");
            return true;
        }

        uint8 level = player->GetLevel();
        GuardianSlotData& s = data->slots[emptySlot];
        uint32 spells[MAX_GUARDIAN_SPELLS];
        BuildCaptureSpells(player, s, creatureEntry, nullptr, spells);

        TempSummon* guardian = SummonCapturedGuardian(player, creatureEntry, level, ARCHETYPE_DPS, spells,
            static_cast<uint8>(emptySlot));
        if (!guardian)
        {
            handler->PSendSysMessage("Failed to summon guardian.");
            return true;
        }

        s.guardianGuid      = guardian->GetGUID();
        s.guardianEntry     = creatureEntry;
        s.guardianLevel     = level;
        s.guardianHealth    = guardian->GetHealth();
        s.guardianPowerType = guardian->getPowerType();
        s.guardianPower     = guardian->GetPower(Powers(s.guardianPowerType));
        s.archetype         = ARCHETYPE_DPS;
        s.displayId         = guardian->GetDisplayId();
        s.equipmentId       = 0;
        memcpy(s.spellSlots, spells, sizeof(spells));

        SaveGuardianSlotToDb(player, &s, static_cast<uint8>(emptySlot));

        handler->PSendSysMessage("GM captured {} (Entry {}) in slot {} at level {}.",
            cInfo->Name, creatureEntry, emptySlot + 1, level);

        SendFullSlotState(player, static_cast<uint8>(emptySlot), s);

        return true;
    }

    static bool HandleDismissCommand(ChatHandler* handler)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 slot = FindTargetedGuardianSlot(player, data);

        if (slot < 0)
        {
            handler->PSendSysMessage("Target one of your guardians to dismiss it.");
            return true;
        }

        if (!data->slots[slot].IsActive())
        {
            handler->PSendSysMessage("That guardian is not currently summoned.");
            return true;
        }

        DismissGuardianSlot(player, static_cast<uint8>(slot));
        handler->PSendSysMessage("Guardian in slot {} has been dismissed.", slot + 1);

        return true;
    }

    static bool HandleInfoCommand(ChatHandler* handler)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 slot = FindTargetedGuardianSlot(player, data);

        if (slot >= 0)
        {
            // Show info for targeted guardian
            GuardianSlotData& s = data->slots[slot];
            Creature* guardian = s.IsActive() ? ObjectAccessor::GetCreature(*player, s.guardianGuid) : nullptr;
            CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(s.guardianEntry);
            std::string name = cInfo ? cInfo->Name : "Guardian";

            handler->PSendSysMessage("=== Guardian Slot {} ===", slot + 1);
            handler->PSendSysMessage("Name: {}", name);
            handler->PSendSysMessage("Level: {}", s.guardianLevel);
            if (guardian)
                handler->PSendSysMessage("Health: {} / {}", guardian->GetHealth(), guardian->GetMaxHealth());
            handler->PSendSysMessage("Entry: {}", s.guardianEntry);
            handler->PSendSysMessage("Archetype: {}{}", ArchetypeName(s.archetype),
                s.archetype == ARCHETYPE_DPS ? (s.rangedDps ? " (Ranged)" : " (Melee)") : "");
            handler->PSendSysMessage("Resource: {} ({})", PowerTypeName(s.guardianPowerType),
                s.powerChosen ? "chosen" : "default");
            handler->PSendSysMessage("Status: {}", s.IsActive() ? "Active" : "Stored");
            if (s.signalSlot < MAX_GUARDIAN_SPELLS && s.spellSlots[s.signalSlot])
            {
                SpellInfo const* signalInfo = sSpellMgr->GetSpellInfo(s.spellSlots[s.signalSlot]);
                handler->PSendSysMessage("Signal: {} (spell slot {})",
                    signalInfo ? signalInfo->SpellName[0] : "Unknown", s.signalSlot + 1);
            }

            // Bonus stats
            bool anyBonus = s.bonusStrength > 0 || s.bonusAgility > 0 ||
                            s.bonusIntellect > 0 || s.bonusStamina > 0 ||
                            s.bonusAttackPower > 0 || s.bonusSpellPower > 0 ||
                            s.bonusCritRating > 0 || s.bonusDodgeRating > 0 ||
                            s.bonusParryRating > 0 || s.bonusHasteRating > 0 ||
                            s.bonusHitRating > 0 || s.bonusArmorPenRating > 0 ||
                            s.bonusExpertiseRating > 0 || s.bonusBlockRating > 0 ||
                            s.bonusBlockValue > 0 || s.bonusArmor > 0 ||
                            s.bonusWeaponDmg > 0.0f ||
                            s.bonusResHoly > 0 || s.bonusResFire > 0 || s.bonusResNature > 0 ||
                            s.bonusResFrost > 0 || s.bonusResShadow > 0 || s.bonusResArcane > 0;
            if (anyBonus)
            {
                handler->PSendSysMessage("--- Bonus Stats ---");
                if (s.bonusStrength > 0)
                    handler->PSendSysMessage("  STR: +{} (+{:.0f} melee AP)", s.bonusStrength, GetBonusMeleeAP(s));
                if (s.bonusAgility > 0)
                    handler->PSendSysMessage("  AGI: +{} (+{:.2f}% crit)", s.bonusAgility, static_cast<float>(s.bonusAgility) / 62.5f);
                if (s.bonusIntellect > 0)
                    handler->PSendSysMessage("  INT: +{} (+{} mana, +{} SP)", s.bonusIntellect, GetBonusMana(s), s.bonusIntellect);
                if (s.bonusStamina > 0)
                    handler->PSendSysMessage("  STA: +{} (+{} HP)", s.bonusStamina, GetBonusHealth(s));
                if (s.bonusAttackPower > 0)
                    handler->PSendSysMessage("  Attack Power: +{}", s.bonusAttackPower);
                if (s.bonusSpellPower > 0)
                    handler->PSendSysMessage("  Spell Power: +{}", s.bonusSpellPower);
                if (s.bonusCritRating > 0)
                    handler->PSendSysMessage("  Crit Rating: +{} (+{:.2f}%)", s.bonusCritRating, static_cast<float>(s.bonusCritRating) / CRIT_RATING_PER_PCT);
                if (s.bonusDodgeRating > 0)
                    handler->PSendSysMessage("  Dodge Rating: +{} (+{:.2f}%)", s.bonusDodgeRating, GetBonusDodgePct(s));
                if (s.bonusParryRating > 0)
                    handler->PSendSysMessage("  Parry Rating: +{} (+{:.2f}%)", s.bonusParryRating, GetBonusParryPct(s));
                if (s.bonusHasteRating > 0)
                    handler->PSendSysMessage("  Haste Rating: +{} (+{:.2f}%)", s.bonusHasteRating, GetBonusHastePct(s));
                if (s.bonusHitRating > 0)
                    handler->PSendSysMessage("  Hit Rating: +{}", s.bonusHitRating);
                if (s.bonusArmorPenRating > 0)
                    handler->PSendSysMessage("  Armor Pen: +{}", s.bonusArmorPenRating);
                if (s.bonusExpertiseRating > 0)
                    handler->PSendSysMessage("  Expertise: +{}", s.bonusExpertiseRating);
                if (s.bonusBlockRating > 0)
                    handler->PSendSysMessage("  Block Rating: +{} (+{:.2f}%)", s.bonusBlockRating, GetBonusBlockPct(s));
                if (s.bonusBlockValue > 0)
                    handler->PSendSysMessage("  Block Value: +{}", s.bonusBlockValue);
                if (s.bonusArmor > 0)
                    handler->PSendSysMessage("  Armor: +{}", s.bonusArmor);
                if (s.bonusWeaponDmg > 0.0f)
                    handler->PSendSysMessage("  Weapon Dmg: +{:.1f}", s.bonusWeaponDmg);
                if (s.bonusResHoly > 0)
                    handler->PSendSysMessage("  Holy Res: +{}", s.bonusResHoly);
                if (s.bonusResFire > 0)
                    handler->PSendSysMessage("  Fire Res: +{}", s.bonusResFire);
                if (s.bonusResNature > 0)
                    handler->PSendSysMessage("  Nature Res: +{}", s.bonusResNature);
                if (s.bonusResFrost > 0)
                    handler->PSendSysMessage("  Frost Res: +{}", s.bonusResFrost);
                if (s.bonusResShadow > 0)
                    handler->PSendSysMessage("  Shadow Res: +{}", s.bonusResShadow);
                if (s.bonusResArcane > 0)
                    handler->PSendSysMessage("  Arcane Res: +{}", s.bonusResArcane);
            }
        }
        else
        {
            // Show summary of all slots
            handler->PSendSysMessage("=== Guardian Slots ===");
            bool anyOccupied = false;
            for (uint8 i = 0; i < config.maxSlots; ++i)
            {
                GuardianSlotData& s = data->slots[i];
                if (s.IsOccupied())
                {
                    CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(s.guardianEntry);
                    std::string name = cInfo ? cInfo->Name : "Guardian";
                    handler->PSendSysMessage("[{}] {} ({}) - {}",
                        i + 1, name, ArchetypeName(s.archetype), s.IsActive() ? "Active" : "Stored");
                    anyOccupied = true;
                }
                else
                {
                    handler->PSendSysMessage("[{}] Empty", i + 1);
                }
            }
            if (!anyOccupied)
                handler->PSendSysMessage("No guardians captured. Target a creature and use .capture!");
        }

        return true;
    }

    static bool HandleTeachCommand(ChatHandler* handler, uint32 slot, uint32 spellId)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 guardianSlot = FindTargetedGuardianSlot(player, data);

        if (guardianSlot < 0)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Target one of your guardians first.");
            return true;
        }

        GuardianSlotData& s = data->slots[guardianSlot];
        if (!s.IsActive())
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r That guardian is not currently summoned.");
            return true;
        }

        if (slot < 1 || slot > MAX_GUARDIAN_SPELLS)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Invalid slot (1-{}).", MAX_GUARDIAN_SPELLS);
            return true;
        }

        Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid);
        if (!guardian)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Guardian not found.");
            return true;
        }

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Spell does not exist.");
            return true;
        }

        // Require a resource type to be chosen before teaching spells with a power cost
        bool hasPowerCost = spellInfo->PowerType != POWER_HEALTH &&
            (spellInfo->ManaCost > 0 || spellInfo->ManaCostPercentage > 0);
        if (hasPowerCost && !s.powerChosen)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Choose a resource type for this guardian before teaching spells that cost resources.");
            return true;
        }

        // Check power type compatibility
        if (spellInfo->PowerType != POWER_HEALTH &&
            spellInfo->ManaCost > 0 &&
            static_cast<uint8>(spellInfo->PowerType) != guardian->getPowerType())
        {
            std::string powerName;
            switch (spellInfo->PowerType)
            {
                case POWER_MANA:   powerName = "Mana"; break;
                case POWER_RAGE:   powerName = "Rage"; break;
                case POWER_ENERGY: powerName = "Energy"; break;
                case POWER_FOCUS:  powerName = "Focus"; break;
                default:           powerName = "an unknown resource"; break;
            }
            handler->PSendSysMessage("|cffff0000[Guardian]|r This guardian cannot use {} spells.", powerName);
            return true;
        }

        if (spellInfo->PowerType != POWER_HEALTH &&
            spellInfo->ManaCostPercentage > 0 &&
            static_cast<uint8>(spellInfo->PowerType) != guardian->getPowerType())
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r This guardian lacks the required resource for this spell.");
            return true;
        }

        uint32 slotIdx = slot - 1;

        CapturedGuardianAI* ai = dynamic_cast<CapturedGuardianAI*>(guardian->AI());
        if (ai)
            ai->SetSpell(slotIdx, spellId);

        s.spellSlots[slotIdx] = spellId;
        bool const lostSignal = s.signalSlot == slotIdx && !IsResonanceSignalSpell(spellInfo);
        if (lostSignal)
            s.signalSlot = GUARDIAN_NO_SIGNAL_SLOT;

        SaveGuardianSlotToDb(player, &s, static_cast<uint8>(guardianSlot));

        handler->PSendSysMessage("|cff00ff00[Guardian]|r Learned {} in slot {}.",
            spellInfo->SpellName[0], slot);
        if (lostSignal)
            handler->PSendSysMessage("|cffff0000[Guardian]|r {} cannot be a Signal; this guardian no longer has one.",
                spellInfo->SpellName[0]);

        SendGuardianSpells(player, static_cast<uint8>(guardianSlot), s.spellSlots);
        SendGuardianResonance(player, static_cast<uint8>(guardianSlot), s);

        return true;
    }

    static bool HandleUnlearnCommand(ChatHandler* handler, uint32 slot)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 guardianSlot = FindTargetedGuardianSlot(player, data);

        if (guardianSlot < 0)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Target one of your guardians first.");
            return true;
        }

        GuardianSlotData& s = data->slots[guardianSlot];
        if (!s.IsActive())
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r That guardian is not currently summoned.");
            return true;
        }

        if (slot < 1 || slot > MAX_GUARDIAN_SPELLS)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Invalid slot (1-{}).", MAX_GUARDIAN_SPELLS);
            return true;
        }

        Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid);
        if (!guardian)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Guardian not found.");
            return true;
        }

        uint32 slotIdx = slot - 1;
        uint32 oldSpellId = s.spellSlots[slotIdx];

        if (oldSpellId == 0)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Slot {} is already empty.", slot);
            return true;
        }

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(oldSpellId);
        std::string spellName = spellInfo ? spellInfo->SpellName[0] : "Unknown";

        CapturedGuardianAI* ai = dynamic_cast<CapturedGuardianAI*>(guardian->AI());
        if (ai)
            ai->SetSpell(slotIdx, 0);

        s.spellSlots[slotIdx] = 0;
        bool const lostSignal = s.signalSlot == slotIdx;
        if (lostSignal)
            s.signalSlot = GUARDIAN_NO_SIGNAL_SLOT;

        SaveGuardianSlotToDb(player, &s, static_cast<uint8>(guardianSlot));

        handler->PSendSysMessage("|cff00ff00[Guardian]|r Unlearned {} from slot {}.", spellName, slot);
        if (lostSignal)
            handler->PSendSysMessage("|cff00ff00[Guardian]|r {} was this guardian's Signal; it no longer has one.",
                spellName);

        SendGuardianSpells(player, static_cast<uint8>(guardianSlot), s.spellSlots);
        SendGuardianResonance(player, static_cast<uint8>(guardianSlot), s);

        return true;
    }

    static bool HandleSwapCommand(ChatHandler* handler, uint32 slot1, uint32 slot2)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 guardianSlot = FindTargetedGuardianSlot(player, data);

        if (guardianSlot < 0)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Target one of your guardians first.");
            return true;
        }

        GuardianSlotData& s = data->slots[guardianSlot];
        if (!s.IsActive())
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r That guardian is not currently summoned.");
            return true;
        }

        if (slot1 < 1 || slot1 > MAX_GUARDIAN_SPELLS || slot2 < 1 || slot2 > MAX_GUARDIAN_SPELLS || slot1 == slot2)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Invalid slots (1-{}).", MAX_GUARDIAN_SPELLS);
            return true;
        }

        uint32 idx1 = slot1 - 1;
        uint32 idx2 = slot2 - 1;

        std::swap(s.spellSlots[idx1], s.spellSlots[idx2]);
        // The Signal designation follows its spell
        if (s.signalSlot == idx1)
            s.signalSlot = static_cast<uint8>(idx2);
        else if (s.signalSlot == idx2)
            s.signalSlot = static_cast<uint8>(idx1);

        Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid);
        if (guardian)
        {
            CapturedGuardianAI* ai = dynamic_cast<CapturedGuardianAI*>(guardian->AI());
            if (ai)
            {
                ai->SetSpell(idx1, s.spellSlots[idx1]);
                ai->SetSpell(idx2, s.spellSlots[idx2]);
            }
        }

        SaveGuardianSlotToDb(player, &s, static_cast<uint8>(guardianSlot));
        SendGuardianSpells(player, static_cast<uint8>(guardianSlot), s.spellSlots);
        SendGuardianResonance(player, static_cast<uint8>(guardianSlot), s);

        return true;
    }

    static bool HandleFeedCommand(ChatHandler* handler, uint32 itemEntry)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 guardianSlot = FindTargetedGuardianSlot(player, data);

        if (guardianSlot < 0)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Target one of your guardians first.");
            return true;
        }

        GuardianSlotData& s = data->slots[guardianSlot];

        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemEntry);
        if (!proto)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Item does not exist.");
            return true;
        }

        // Must be equipment (weapon, armor, jewelry)
        if (proto->Class != ITEM_CLASS_WEAPON && proto->Class != ITEM_CLASS_ARMOR)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Only weapons and armor can be fed to guardians.");
            return true;
        }

        // Find the item in player's inventory
        Item* item = player->GetItemByEntry(itemEntry);
        if (!item)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r You don't have that item.");
            return true;
        }

        // Level check: item RequiredLevel within 15 of guardian level
        if (proto->RequiredLevel > 0 &&
            static_cast<int32>(proto->RequiredLevel) > static_cast<int32>(s.guardianLevel) + 15)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Item level requirement too high for this guardian.");
            return true;
        }

        std::string itemName = proto->Name1;

        // Snapshot old derived values for live delta
        uint32 oldHP = GetBonusHealth(s);
        uint32 oldMana = GetBonusMana(s);
        uint32 oldArmor = s.bonusArmor;
        float oldHaste = GetBonusHastePct(s);
        int32 oldResH = s.bonusResHoly, oldResF = s.bonusResFire, oldResN = s.bonusResNature;
        int32 oldResFr = s.bonusResFrost, oldResS = s.bonusResShadow, oldResA = s.bonusResArcane;

        ExtractItemBonuses(item, s);

        // Destroy one copy of the item
        player->DestroyItemCount(itemEntry, 1, true);

        // Apply delta to live guardian if summoned
        // Damage/crit/dodge/parry deltas are automatic via UnitScript hooks
        if (s.IsActive())
        {
            Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid);
            if (guardian && guardian->IsAlive())
            {
                uint32 newHP = GetBonusHealth(s);
                if (newHP > oldHP)
                {
                    uint32 hpDelta = newHP - oldHP;
                    guardian->SetStatFlatModifier(UNIT_MOD_HEALTH, TOTAL_VALUE,
                        static_cast<float>(newHP));
                    guardian->UpdateMaxHealth();
                    uint32 newMaxHP = guardian->GetMaxHealth();
                    guardian->SetHealth(std::min(guardian->GetHealth() + hpDelta, newMaxHP));
                }
                uint32 newMana = GetBonusMana(s);
                if (newMana > oldMana && guardian->getPowerType() == POWER_MANA)
                {
                    uint32 manaDelta = newMana - oldMana;
                    guardian->SetStatFlatModifier(UNIT_MOD_MANA, TOTAL_VALUE,
                        static_cast<float>(newMana));
                    guardian->UpdateMaxPower(POWER_MANA);
                    uint32 newMaxMana = guardian->GetMaxPower(POWER_MANA);
                    guardian->SetPower(POWER_MANA,
                        std::min(guardian->GetPower(POWER_MANA) + manaDelta, newMaxMana));
                }
                uint32 armorDelta = s.bonusArmor - oldArmor;
                if (armorDelta > 0)
                    guardian->SetArmor(guardian->GetArmor() + armorDelta);
                float newHaste = GetBonusHastePct(s);
                float hasteDelta = newHaste - oldHaste;
                if (hasteDelta > 0.0f)
                {
                    guardian->ApplyAttackTimePercentMod(BASE_ATTACK, hasteDelta, true);
                    guardian->ApplyCastTimePercentMod(hasteDelta, true);
                }
                int32 resHDelta = s.bonusResHoly - oldResH;
                if (resHDelta > 0) guardian->SetResistance(SPELL_SCHOOL_HOLY, static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_HOLY)) + resHDelta);
                int32 resFDelta = s.bonusResFire - oldResF;
                if (resFDelta > 0) guardian->SetResistance(SPELL_SCHOOL_FIRE, static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_FIRE)) + resFDelta);
                int32 resNDelta = s.bonusResNature - oldResN;
                if (resNDelta > 0) guardian->SetResistance(SPELL_SCHOOL_NATURE, static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_NATURE)) + resNDelta);
                int32 resFrDelta = s.bonusResFrost - oldResFr;
                if (resFrDelta > 0) guardian->SetResistance(SPELL_SCHOOL_FROST, static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_FROST)) + resFrDelta);
                int32 resSDelta = s.bonusResShadow - oldResS;
                if (resSDelta > 0) guardian->SetResistance(SPELL_SCHOOL_SHADOW, static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_SHADOW)) + resSDelta);
                int32 resADelta = s.bonusResArcane - oldResA;
                if (resADelta > 0) guardian->SetResistance(SPELL_SCHOOL_ARCANE, static_cast<int32>(guardian->GetResistance(SPELL_SCHOOL_ARCANE)) + resADelta);
            }
        }

        SaveGuardianSlotToDb(player, &s, static_cast<uint8>(guardianSlot));
        SendGuardianBonuses(player, static_cast<uint8>(guardianSlot), s);

        handler->PSendSysMessage("|cff00ff00[Guardian]|r Fed {} to guardian in slot {}.", itemName, guardianSlot + 1);

        return true;
    }

    static bool HandleFeedPreviewCommand(ChatHandler* handler, uint32 itemEntry)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 guardianSlot = FindTargetedGuardianSlot(player, data);

        if (guardianSlot < 0)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Target one of your guardians first.");
            return true;
        }

        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemEntry);
        if (!proto)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Item does not exist.");
            return true;
        }

        if (proto->Class != ITEM_CLASS_WEAPON && proto->Class != ITEM_CLASS_ARMOR)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Only weapons and armor can be fed to guardians.");
            return true;
        }

        Item* item = player->GetItemByEntry(itemEntry);
        if (!item)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r You don't have that item.");
            return true;
        }

        GuardianSlotData& s = data->slots[guardianSlot];

        if (proto->RequiredLevel > 0 &&
            static_cast<int32>(proto->RequiredLevel) > static_cast<int32>(s.guardianLevel) + 15)
        {
            handler->PSendSysMessage("|cffff0000[Guardian]|r Item level requirement too high for this guardian.");
            return true;
        }

        // Compute preview by extracting into a temporary slot copy
        GuardianSlotData preview;
        memset(&preview, 0, sizeof(preview));
        ExtractItemBonuses(item, preview);

        // Send FEEDPREVIEW addon message with new stat format
        std::ostringstream ss;
        ss << ADDON_PREFIX << "\tFEEDPREVIEW:" << (uint32)guardianSlot
           << ":" << itemEntry
           << ":" << preview.bonusStrength
           << ":" << preview.bonusAgility
           << ":" << preview.bonusIntellect
           << ":" << preview.bonusStamina
           << ":" << preview.bonusAttackPower
           << ":" << preview.bonusSpellPower
           << ":" << preview.bonusCritRating
           << ":" << preview.bonusDodgeRating
           << ":" << preview.bonusParryRating
           << ":" << preview.bonusHasteRating
           << ":" << preview.bonusHitRating
           << ":" << preview.bonusBlockRating
           << ":" << preview.bonusBlockValue
           << ":" << preview.bonusArmor
           << ":" << std::fixed << std::setprecision(1) << preview.bonusWeaponDmg
           << ":" << preview.bonusResHoly
           << ":" << preview.bonusResFire
           << ":" << preview.bonusResNature
           << ":" << preview.bonusResFrost
           << ":" << preview.bonusResShadow
           << ":" << preview.bonusResArcane;
        SendCaptureAddonMessage(player, ss.str());

        return true;
    }
};

// ============================================================================
// Player Script — Handle teleport, logout, login
// ============================================================================

class CreatureCapturePlayerScript : public PlayerScript
{
public:
    CreatureCapturePlayerScript() : PlayerScript("CreatureCapturePlayerScript", {
        PLAYERHOOK_ON_LOGIN,
        PLAYERHOOK_ON_LOGOUT,
        PLAYERHOOK_ON_UPDATE,
        PLAYERHOOK_ON_BEFORE_TELEPORT,
        PLAYERHOOK_ON_MAP_CHANGED,
        PLAYERHOOK_ON_LEVEL_CHANGED,
        PLAYERHOOK_ON_CREATURE_KILL
    }) {}

    void OnPlayerLogin(Player* player) override
    {
        if (!config.enabled)
            return;

        LoadGuardiansFromDb(player);

        if (!player->HasItemCount(ITEM_TESSERACT, 1))
        {
            if (player->AddItem(ITEM_TESSERACT, 1))
            {
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cff00ff00[Creature Capture]|r You have received a Tesseract! Use it to capture and summon guardians.");
            }
        }

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        bool anyOccupied = false;
        for (uint8 i = 0; i < config.maxSlots; ++i)
        {
            GuardianSlotData& s = data->slots[i];
            if (!s.IsOccupied())
                continue;

            anyOccupied = true;
            CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(s.guardianEntry);
            std::string name = cInfo ? cInfo->Name : "Guardian";

            if (!s.dismissed)
            {
                // Auto-summon guardians that were not explicitly dismissed
                if (SummonGuardianSlot(player, i, false))
                {
                    ChatHandler(player->GetSession()).PSendSysMessage(
                        "|cff00ff00[Creature Capture]|r Slot {}: {} ({}) summoned.",
                        i + 1, name, ArchetypeName(s.archetype));
                }
            }
            else
            {
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cff00ff00[Creature Capture]|r Slot {}: {} ({}) stored in Tesseract.",
                    i + 1, name, ArchetypeName(s.archetype));
            }
        }

        if (anyOccupied)
        {
            SendAllSlotsState(player);
        }
        else if (config.announce)
        {
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cff00ff00[Creature Capture]|r Target a creature and use your Tesseract to capture it!");
        }
    }

    void OnPlayerUpdate(Player* player, uint32 /*p_time*/) override
    {
        if (!config.enabled)
            return;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        bool mountedOrFlying = player->IsMounted() || player->IsInFlight();

        if (mountedOrFlying)
        {
            // Temporarily despawn any active guardians while mounted/flying
            for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
            {
                GuardianSlotData& s = data->slots[i];
                if (!s.IsActive())
                    continue;

                SnapshotGuardianSlot(player, i);
                if (Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid))
                    guardian->DespawnOrUnsummon();
                s.guardianGuid.Clear();
                SendGuardianDismiss(player, i);
            }
        }
        else
        {
            // Resummon any occupied, non-dismissed guardians that aren't currently active
            for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
            {
                GuardianSlotData& s = data->slots[i];
                if (s.IsOccupied() && !s.IsActive() && !s.dismissed)
                    SummonGuardianSlot(player, i);
            }
        }
    }

    void OnPlayerLogout(Player* player) override
    {
        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");

        // Snapshot & despawn all active guardians, preserving their dismissed state
        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
        {
            GuardianSlotData& s = data->slots[i];
            if (!s.IsActive())
                continue;
            SnapshotGuardianSlot(player, i);
            if (Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid))
                guardian->DespawnOrUnsummon();
            s.guardianGuid.Clear();
        }
        SaveAllGuardiansToDb(player);
    }

    bool OnPlayerBeforeTeleport(Player* player, uint32 mapId, float x, float y, float z, float /*orientation*/, uint32 /*options*/, Unit* /*target*/) override
    {
        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        bool sameMap = (player->GetMapId() == mapId);

        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
        {
            GuardianSlotData& s = data->slots[i];
            if (!s.IsActive())
                continue;

            Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid);
            if (!guardian)
            {
                s.guardianGuid.Clear();
                continue;
            }

            if (sameMap)
            {
                // Same map: teleport guardian to new position with staggered angle
                float angle = GUARDIAN_FOLLOW_ANGLES[i % MAX_GUARDIAN_SLOTS];
                float gx = x + GUARDIAN_FOLLOW_DIST * std::cos(angle);
                float gy = y + GUARDIAN_FOLLOW_DIST * std::sin(angle);
                guardian->NearTeleportTo(gx, gy, z, guardian->GetOrientation());
            }
            else
            {
                // Cross-map: snapshot & despawn but don't mark dismissed (will auto-resummon)
                SnapshotGuardianSlot(player, i);
                guardian->DespawnOrUnsummon();
                s.guardianGuid.Clear();
                SendGuardianDismiss(player, i);
            }
        }

        return true;
    }

    void OnPlayerLevelChanged(Player* player, uint8 /*oldLevel*/) override
    {
        if (!config.enabled)
            return;

        uint8 newLevel = player->GetLevel();
        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");

        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
        {
            GuardianSlotData& s = data->slots[i];
            if (!s.IsOccupied())
                continue;

            s.guardianLevel = newLevel;

            if (s.IsActive())
            {
                Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid);
                if (guardian && guardian->IsAlive())
                {
                    guardian->SetLevel(newLevel);

                    // Recalculate power for new level
                    if (s.powerChosen)
                    {
                        Powers pType = Powers(s.guardianPowerType);
                        uint32 maxPower = CalculateMaxPower(pType, newLevel);
                        if (pType == POWER_MANA)
                        {
                            guardian->SetCreateMana(CalculateBaseMana(newLevel));
                            guardian->SetStatFlatModifier(UNIT_MOD_MANA, BASE_VALUE, static_cast<float>(maxPower));
                            guardian->UpdateMaxPower(POWER_MANA);
                        }
                        else
                            guardian->SetMaxPower(pType, maxPower);
                    }
                }
            }

            SaveGuardianSlotToDb(player, &s, i);
        }
    }

    void OnPlayerMapChanged(Player* player) override
    {
        // Re-summon guardians that were temporarily despawned for map change
        for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
            SummonGuardianSlot(player, i, false);
    }

    void OnPlayerCreatureKill(Player* player, Creature* killed) override
    {
        if (!config.enabled || !player || !killed)
            return;

        TryLeechFromKill(player, killed);
    }
};

// ============================================================================
// World Script — Load config
// ============================================================================

class CreatureCaptureWorldScript : public WorldScript
{
public:
    CreatureCaptureWorldScript() : WorldScript("CreatureCaptureWorldScript") {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        config.Load();
    }
};

// ============================================================================
// Tesseract Item Script (multi-slot gossip)
// ============================================================================

class TesseractItemScript : public ItemScript
{
public:
    TesseractItemScript() : ItemScript("item_tesseract") {}

    bool OnUse(Player* player, Item* item, SpellCastTargets const& /*targets*/) override
    {
        if (!player || !item)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");

        // Check if targeting a capturable creature
        Creature* target = ObjectAccessor::GetCreatureOrPetOrVehicle(*player, player->GetTarget());
        if (target)
        {
            std::string error;
            if (CanCaptureCreature(player, target, error))
            {
                int8 emptySlot = data->FindEmptySlot();
                if (emptySlot >= 0)
                {
                    StartCaptureChannel(player, target, static_cast<uint8>(emptySlot),
                        [&](std::string const& msg)
                        {
                            ChatHandler(player->GetSession()).PSendSysMessage("{}", msg);
                        });
                    return true;
                }
                else
                {
                    ChatHandler(player->GetSession()).PSendSysMessage(
                        "|cffff0000[Tesseract]|r All guardian slots are full. Release a guardian first.");
                    // Fall through to show gossip so they can release
                }
            }
            else if (data->FindSlotByGuid(target->GetGUID()) < 0)
            {
                // Not one of our own guardians — show why capture failed
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cffff0000[Tesseract]|r Cannot capture: {}", error);
            }
        }

        // Build multi-slot gossip menu
        ClearGossipMenuFor(player);

        bool anyOccupied = false;
        for (uint8 i = 0; i < config.maxSlots; ++i)
        {
            GuardianSlotData& s = data->slots[i];

            if (!s.IsOccupied())
                continue;

            anyOccupied = true;
            CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(s.guardianEntry);
            std::string name = cInfo ? cInfo->Name : "Guardian";

            if (s.IsActive())
            {
                // Active guardian — clicking dismisses
                std::string label = "[" + std::to_string(i + 1) + "] Dismiss " + name + " (" + ArchetypeName(s.archetype) + ")";
                AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, label,
                    GOSSIP_SENDER_MAIN, i * 10 + TESSERACT_ACTION_DISMISS);
            }
            else if (!player->IsInCombat())
            {
                // Stored guardian — clicking summons (only outside combat)
                std::string label = "[" + std::to_string(i + 1) + "] Summon " + name + " (" + ArchetypeName(s.archetype) + ")";
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, label,
                    GOSSIP_SENDER_MAIN, i * 10 + TESSERACT_ACTION_SUMMON);
            }
        }

        // Release options (separate, with danger icon)
        for (uint8 i = 0; i < config.maxSlots; ++i)
        {
            GuardianSlotData& s = data->slots[i];
            if (!s.IsOccupied())
                continue;

            CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(s.guardianEntry);
            std::string name = cInfo ? cInfo->Name : "Guardian";
            std::string label = "Release [" + std::to_string(i + 1) + "] " + name + " (permanent)";
            AddGossipItemFor(player, GOSSIP_ICON_BATTLE, label,
                GOSSIP_SENDER_MAIN, i * 10 + TESSERACT_ACTION_RELEASE);
        }

        if (anyOccupied)
        {
            // Check if there are any stored or active guardians for bulk actions
            bool anyStored = false, anyActive = false;
            for (uint8 i = 0; i < config.maxSlots; ++i)
            {
                GuardianSlotData& sl = data->slots[i];
                if (!sl.IsOccupied()) continue;
                if (sl.IsActive()) anyActive = true;
                else               anyStored = true;
            }

            if (anyStored && !player->IsInCombat())
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, ">> Summon All <<",
                    GOSSIP_SENDER_MAIN, TESSERACT_ACTION_SUMMON_ALL);
            if (anyActive)
                AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, ">> Dismiss All <<",
                    GOSSIP_SENDER_MAIN, TESSERACT_ACTION_DISMISS_ALL);
        }
        else
        {
            AddGossipItemFor(player, GOSSIP_ICON_CHAT,
                "Target a creature and use the Tesseract to capture it!",
                GOSSIP_SENDER_MAIN, TESSERACT_ACTION_CLOSE);
        }

        AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Nevermind",
            GOSSIP_SENDER_MAIN, TESSERACT_ACTION_CLOSE);

        SendGossipMenuFor(player, DEFAULT_GOSSIP_MESSAGE, item->GetGUID());
        return true;
    }

    void OnGossipSelect(Player* player, Item* item, uint32 /*sender*/, uint32 action) override
    {
        if (action == TESSERACT_ACTION_CLOSE || action == 0)
        {
            CloseGossipMenuFor(player);
            return;
        }

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");

        // Handle bulk actions
        if (action == TESSERACT_ACTION_SUMMON_ALL)
        {
            CloseGossipMenuFor(player);
            uint32 count = 0;
            for (uint8 i = 0; i < config.maxSlots; ++i)
            {
                if (SummonGuardianSlot(player, i))
                    ++count;
            }
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cff00ff00[Tesseract]|r Summoned {} guardian(s).", count);
            return;
        }

        if (action == TESSERACT_ACTION_DISMISS_ALL)
        {
            CloseGossipMenuFor(player);
            DismissAllGuardians(player);
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cff00ff00[Tesseract]|r All guardians dismissed.");
            return;
        }

        // Decode slot and per-slot action
        uint8 slot = action / 10;
        uint8 localAction = action % 10;

        if (slot >= MAX_GUARDIAN_SLOTS)
        {
            CloseGossipMenuFor(player);
            return;
        }

        GuardianSlotData& s = data->slots[slot];

        switch (localAction)
        {
            case TESSERACT_ACTION_SUMMON:
            {
                CloseGossipMenuFor(player);
                if (!s.IsOccupied())
                {
                    ChatHandler(player->GetSession()).PSendSysMessage("No guardian in slot {}.", slot + 1);
                    return;
                }

                if (s.IsActive())
                {
                    ChatHandler(player->GetSession()).PSendSysMessage("Guardian in slot {} is already summoned.", slot + 1);
                    return;
                }

                TempSummon* guardian = SummonGuardianSlot(player, slot);
                if (guardian)
                {
                    ChatHandler(player->GetSession()).PSendSysMessage(
                        "|cff00ff00[Tesseract]|r {} summoned from slot {}!", guardian->GetName(), slot + 1);
                }
                else
                {
                    ChatHandler(player->GetSession()).PSendSysMessage(
                        "|cffff0000[Tesseract]|r Failed to summon guardian.");
                }
                break;
            }
            case TESSERACT_ACTION_DISMISS:
            {
                CloseGossipMenuFor(player);
                if (!s.IsActive())
                {
                    ChatHandler(player->GetSession()).PSendSysMessage("No active guardian in slot {}.", slot + 1);
                    return;
                }

                DismissGuardianSlot(player, slot);
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cff00ff00[Tesseract]|r Guardian stored from slot {}.", slot + 1);
                break;
            }
            case TESSERACT_ACTION_RELEASE:
            {
                // Show a 3-option confirmation sub-menu instead of acting immediately
                if (!s.IsOccupied())
                {
                    CloseGossipMenuFor(player);
                    return;
                }

                CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(s.guardianEntry);
                std::string name = cInfo ? cInfo->Name : "Guardian";

                uint32 preserveCost = CalculatePreserveCost(s);
                std::string preserveLabel = "Preserve slot progress ("
                    + (preserveCost == 0 ? std::string("free") : FormatMoney(preserveCost))
                    + ") — new guardian inherits spells & stats";

                ClearGossipMenuFor(player);
                AddGossipItemFor(player, GOSSIP_ICON_MONEY_BAG, preserveLabel,
                    GOSSIP_SENDER_MAIN, slot * 10 + TESSERACT_ACTION_RELEASE_PRESERVE,
                    "Release " + name + " but keep all accumulated spells and bonus stats for the next guardian captured here?",
                    preserveCost, false);
                AddGossipItemFor(player, GOSSIP_ICON_BATTLE, "Wipe clean (free) — erase all slot progress",
                    GOSSIP_SENDER_MAIN, slot * 10 + TESSERACT_ACTION_RELEASE_WIPE,
                    "Permanently release " + name + " and erase all accumulated spells and stats from this slot?",
                    0, false);
                AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Cancel",
                    GOSSIP_SENDER_MAIN, TESSERACT_ACTION_CLOSE);
                SendGossipMenuFor(player, DEFAULT_GOSSIP_MESSAGE, item->GetGUID());
                break;
            }
            case TESSERACT_ACTION_RELEASE_PRESERVE:
            {
                CloseGossipMenuFor(player);
                if (!s.IsOccupied())
                    return;

                uint32 preserveCost = CalculatePreserveCost(s);
                if (!player->HasEnoughMoney(preserveCost))
                {
                    ChatHandler(player->GetSession()).PSendSysMessage(
                        "|cffff0000[Tesseract]|r Not enough money. Cost: {}.", FormatMoney(preserveCost));
                    return;
                }

                std::string name = "Guardian";
                if (s.IsActive())
                {
                    if (Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid))
                    {
                        name = guardian->GetName();
                        guardian->DespawnOrUnsummon();
                    }
                }
                else if (CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(s.guardianEntry))
                    name = cInfo->Name;

                if (preserveCost > 0)
                    player->ModifyMoney(-static_cast<int32>(preserveCost));

                s.ClearCreature();
                // Persist the preserved spells/stats so they survive relog
                SaveGuardianSlotToDb(player, &s, slot);

                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cffff6600[Tesseract]|r {} released. Slot progress preserved for the next guardian.", name);

                SendGuardianClear(player, slot);
                break;
            }
            case TESSERACT_ACTION_RELEASE_WIPE:
            {
                CloseGossipMenuFor(player);
                if (!s.IsOccupied())
                    return;

                std::string name = "Guardian";
                if (s.IsActive())
                {
                    if (Creature* guardian = ObjectAccessor::GetCreature(*player, s.guardianGuid))
                    {
                        name = guardian->GetName();
                        guardian->DespawnOrUnsummon();
                    }
                }
                else if (CreatureTemplate const* cInfo = sObjectMgr->GetCreatureTemplate(s.guardianEntry))
                    name = cInfo->Name;

                s.Clear();
                DeleteGuardianSlotFromDb(player, slot);

                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cffff6600[Tesseract]|r {} released. All slot progress erased.", name);

                SendGuardianClear(player, slot);
                break;
            }
            default:
                CloseGossipMenuFor(player);
                break;
        }
    }
};

// ============================================================================
// AllCreatureScript — Gossip injection for archetype selection on guardian NPC
// ============================================================================

class CaptureGuardianGossipScript : public AllCreatureScript
{
public:
    CaptureGuardianGossipScript() : AllCreatureScript("CaptureGuardianGossipScript") { }

    bool CanCreatureGossipHello(Player* player, Creature* creature) override
    {
        if (!config.enabled || !player || !creature)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        int8 slot = data->FindSlotByGuid(creature->GetGUID());
        if (slot < 0)
            return false;

        if (creature->GetOwnerGUID() != player->GetGUID())
            return false;

        // Build the normal gossip menu first
        player->PrepareGossipMenu(creature, creature->GetGossipMenuId(), true);

        GuardianSlotData& s = data->slots[slot];

        // Append archetype selection with slot-encoded actions
        std::string dpsLabel   = std::string("[DPS] Switch to DPS")        + (s.archetype == ARCHETYPE_DPS    ? " (active)" : "");
        std::string tankLabel  = std::string("[Tank] Switch to Tank")      + (s.archetype == ARCHETYPE_TANK   ? " (active)" : "");
        std::string healLabel  = std::string("[Healer] Switch to Healer")  + (s.archetype == ARCHETYPE_HEALER ? " (active)" : "");

        // Encode: 100 + slot*10 + subAction
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, dpsLabel,  GOSSIP_SENDER_MAIN, GUARDIAN_ACTION_BASE + slot * 10 + ARCHETYPE_DPS);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, tankLabel, GOSSIP_SENDER_MAIN, GUARDIAN_ACTION_BASE + slot * 10 + ARCHETYPE_TANK);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, healLabel, GOSSIP_SENDER_MAIN, GUARDIAN_ACTION_BASE + slot * 10 + ARCHETYPE_HEALER);

        // DPS stance: melee vs ranged (only shown for DPS guardians)
        if (s.archetype == ARCHETYPE_DPS)
        {
            std::string meleeLabel = std::string("[Stance] Melee DPS") + (!s.rangedDps ? " (active)" : "");
            std::string rangedLabel = std::string("[Stance] Ranged DPS") + (s.rangedDps ? " (active)" : "");
            AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, meleeLabel,  GOSSIP_SENDER_MAIN, GUARDIAN_ACTION_BASE + slot * 10 + GUARDIAN_DPS_MELEE);
            AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, rangedLabel, GOSSIP_SENDER_MAIN, GUARDIAN_ACTION_BASE + slot * 10 + GUARDIAN_DPS_RANGED);
        }

        // Append resource type selection
        uint32 switchCostCopper = s.powerChosen ? CalculateResourceSwitchCost(s.guardianLevel) : 0;

        struct { uint8 power; const char* name; } resourceTypes[] = {
            { POWER_MANA,   "Mana"   },
            { POWER_RAGE,   "Rage"   },
            { POWER_FOCUS,  "Focus"  },
            { POWER_ENERGY, "Energy" },
        };

        for (auto const& rt : resourceTypes)
        {
            std::string label = std::string("[Resource] Switch to ") + rt.name;
            uint32 actionId = GUARDIAN_ACTION_BASE + slot * 10 + GUARDIAN_RESOURCE_OFFSET + rt.power;
            if (s.powerChosen && s.guardianPowerType == rt.power)
            {
                label += " (active)";
                AddGossipItemFor(player, GOSSIP_ICON_MONEY_BAG, label,
                    GOSSIP_SENDER_MAIN, actionId);
            }
            else if (s.powerChosen)
            {
                AddGossipItemFor(player, GOSSIP_ICON_MONEY_BAG, label,
                    GOSSIP_SENDER_MAIN, actionId,
                    "Switch this guardian's resource type?", switchCostCopper, false);
            }
            else
            {
                label += " (free first pick)";
                AddGossipItemFor(player, GOSSIP_ICON_MONEY_BAG, label,
                    GOSSIP_SENDER_MAIN, actionId);
            }
        }

        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, "Dismiss this guardian", GOSSIP_SENDER_MAIN, GUARDIAN_ACTION_DISMISS);
        AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Nevermind.", GOSSIP_SENDER_MAIN, GUARDIAN_ACTION_CLOSE);

        SendGossipMenuFor(player, player->GetGossipTextId(creature), creature->GetGUID());
        return true;
    }

    bool CanCreatureGossipSelect(Player* player, Creature* creature, uint32 /*sender*/, uint32 action) override
    {
        if (!config.enabled || !player || !creature)
            return false;

        // Only handle our action range
        if (action < GUARDIAN_ACTION_BASE || action > GUARDIAN_ACTION_CLOSE)
            return false;

        CloseGossipMenuFor(player);

        if (action == GUARDIAN_ACTION_CLOSE)
            return true;

        if (action == GUARDIAN_ACTION_DISMISS)
        {
            CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
            int8 slot = data->FindSlotByGuid(creature->GetGUID());
            if (slot < 0 || !data->slots[slot].IsActive())
                return false;

            std::string name = creature->GetName();
            DismissGuardianSlot(player, static_cast<uint8>(slot));
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cff00ff00[Tesseract]|r {} stored from slot {}.", name, slot + 1);
            return true;
        }

        // Decode: slot = (action - 100) / 10, subAction = (action - 100) % 10
        uint8 slot = (action - GUARDIAN_ACTION_BASE) / 10;
        uint8 subAction = (action - GUARDIAN_ACTION_BASE) % 10;

        if (slot >= MAX_GUARDIAN_SLOTS)
            return false;

        CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
        GuardianSlotData& s = data->slots[slot];

        if (!s.IsActive() || s.guardianGuid != creature->GetGUID())
            return false;

        // Resource type change (subAction 3-6)
        if (subAction >= GUARDIAN_RESOURCE_OFFSET && subAction <= GUARDIAN_RESOURCE_OFFSET + 3)
        {
            uint8 newPowerType = subAction - GUARDIAN_RESOURCE_OFFSET;

            if (s.powerChosen && s.guardianPowerType == newPowerType)
            {
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cff00ff00[Guardian]|r Already using {}.", PowerTypeName(newPowerType));
                return true;
            }

            // Check gold cost: first pick is free, subsequent picks cost gold
            if (s.powerChosen)
            {
                uint32 costCopper = CalculateResourceSwitchCost(s.guardianLevel);
                if (player->GetMoney() < costCopper)
                {
                    uint32 goldPart = costCopper / 10000;
                    uint32 silverPart = (costCopper % 10000) / 100;
                    ChatHandler(player->GetSession()).PSendSysMessage(
                        "|cffff0000[Guardian]|r Not enough gold. Cost: {}g {}s.", goldPart, silverPart);
                    return true;
                }
                player->ModifyMoney(-static_cast<int32>(costCopper));

                uint32 goldPart = costCopper / 10000;
                uint32 silverPart = (costCopper % 10000) / 100;
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cff00ff00[Guardian]|r Switched to {} for {}g {}s.",
                    PowerTypeName(newPowerType), goldPart, silverPart);
            }
            else
            {
                s.powerChosen = true;
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cff00ff00[Guardian]|r Switched to {} (free first pick).", PowerTypeName(newPowerType));
            }

            s.guardianPowerType = newPowerType;

            // Apply to live creature
            Powers pType = Powers(newPowerType);
            creature->setPowerType(pType);
            uint32 maxPower = CalculateMaxPower(pType, s.guardianLevel);
            if (pType == POWER_MANA)
            {
                creature->SetCreateMana(CalculateBaseMana(s.guardianLevel));
                creature->SetStatFlatModifier(UNIT_MOD_MANA, BASE_VALUE, static_cast<float>(maxPower));
                creature->UpdateMaxPower(POWER_MANA);
                creature->SetPower(POWER_MANA, creature->GetMaxPower(POWER_MANA));
            }
            else
            {
                creature->SetMaxPower(pType, maxPower);
                creature->SetPower(pType, pType == POWER_RAGE ? 0 : maxPower);
            }

            SaveGuardianSlotToDb(player, &s, slot);
            SendGuardianPower(player, slot, newPowerType);

            return true;
        }

        // DPS stance change (subAction 7-8)
        if (subAction == GUARDIAN_DPS_MELEE || subAction == GUARDIAN_DPS_RANGED)
        {
            bool wantRanged = (subAction == GUARDIAN_DPS_RANGED);

            if (s.archetype != ARCHETYPE_DPS)
            {
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cffff0000[Guardian]|r Must be DPS archetype to change stance.");
                return true;
            }

            if (s.rangedDps == wantRanged)
            {
                ChatHandler(player->GetSession()).PSendSysMessage(
                    "|cff00ff00[Guardian]|r Already in {} DPS stance.", wantRanged ? "Ranged" : "Melee");
                return true;
            }

            s.rangedDps = wantRanged;

            CapturedGuardianAI* ai = dynamic_cast<CapturedGuardianAI*>(creature->AI());
            if (ai)
                ai->SetRangedDps(wantRanged);

            SaveGuardianSlotToDb(player, &s, slot);

            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cff00ff00[Guardian]|r Slot {} switched to {} DPS stance.", slot + 1, wantRanged ? "Ranged" : "Melee");

            return true;
        }

        // Archetype change (subAction 0-2)
        if (subAction > ARCHETYPE_HEALER)
            return false;

        uint8 newArchetype = subAction;

        if (s.archetype == newArchetype)
        {
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cff00ff00[Guardian]|r Already set to {} archetype.", ArchetypeName(newArchetype));
            return true;
        }

        s.archetype = newArchetype;

        // Reset ranged DPS stance when switching away from DPS
        if (newArchetype != ARCHETYPE_DPS)
            s.rangedDps = false;

        CapturedGuardianAI* ai = dynamic_cast<CapturedGuardianAI*>(creature->AI());
        if (ai)
        {
            ai->SetArchetype(newArchetype);
            if (newArchetype != ARCHETYPE_DPS)
                ai->SetRangedDps(false);
        }

        SaveGuardianSlotToDb(player, &s, slot);

        ChatHandler(player->GetSession()).PSendSysMessage(
            "|cff00ff00[Guardian]|r Slot {} switched to {} archetype.", slot + 1, ArchetypeName(newArchetype));

        SendGuardianArchetype(player, slot, newArchetype);

        return true;
    }
};

// ============================================================================
// UnitScript — Damage scaling and melee outcome hooks for guardian bonuses
// ============================================================================

// Helper: find the GuardianSlotData for a unit if it's a captured guardian
Player* GetCapturedGuardianOwner(Unit const* unit)
{
    if (!unit || !unit->IsCreature())
        return nullptr;

    if (!dynamic_cast<CapturedGuardianAI const*>(unit->ToCreature()->AI()))
        return nullptr;

    ObjectGuid ownerGuid = unit->GetOwnerGUID();
    if (ownerGuid.IsEmpty())
        return nullptr;

    return ObjectAccessor::GetPlayer(*unit, ownerGuid);
}

bool HasActiveCapturedGuardian(Player* player)
{
    CapturedGuardianData const* data = player->CustomData.Get<CapturedGuardianData>("CapturedGuardian");
    if (!data)
        return false;

    for (GuardianSlotData const& slot : data->slots)
        if (slot.IsActive())
            return true;

    return false;
}

std::vector<ObjectGuid> GetSummonedCapturedGuardians(Player* player)
{
    std::vector<ObjectGuid> guids;
    if (CapturedGuardianData const* data = player->CustomData.Get<CapturedGuardianData>("CapturedGuardian"))
        for (GuardianSlotData const& slot : data->slots)
            if (slot.IsActive())
                guids.push_back(slot.guardianGuid);

    return guids;
}

std::vector<CapturedGuardianSignal> GetCapturedGuardianSignals(Player* player)
{
    std::vector<CapturedGuardianSignal> signals;
    CapturedGuardianData const* data = player->CustomData.Get<CapturedGuardianData>("CapturedGuardian");
    if (!data)
        return signals;

    for (uint8 i = 0; i < MAX_GUARDIAN_SLOTS; ++i)
    {
        GuardianSlotData const& slot = data->slots[i];
        if (slot.IsActive() && slot.signalSlot < MAX_GUARDIAN_SPELLS && slot.spellSlots[slot.signalSlot])
            signals.push_back({ i, slot.guardianGuid, slot.spellSlots[slot.signalSlot] });
    }

    return signals;
}

int8 GetSelectedCapturedGuardianSlot(Player* player)
{
    CapturedGuardianData* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    int8 const slot = FindTargetedGuardianSlot(player, data);
    return slot >= 0 && data->slots[slot].IsActive() ? slot : -1;
}

bool IsCapturedGuardianSlotOccupied(Player* player, uint8 slot)
{
    CapturedGuardianData const* data = player->CustomData.Get<CapturedGuardianData>("CapturedGuardian");
    return data && slot < MAX_GUARDIAN_SLOTS && data->slots[slot].IsOccupied();
}

uint32 GetCapturedGuardianSpell(Player* player, uint8 slot, uint8 spellSlot)
{
    CapturedGuardianData const* data = player->CustomData.Get<CapturedGuardianData>("CapturedGuardian");
    if (!data || slot >= MAX_GUARDIAN_SLOTS || spellSlot >= MAX_GUARDIAN_SPELLS)
        return 0;

    return data->slots[slot].spellSlots[spellSlot];
}

void SetCapturedGuardianSignalSlot(Player* player, uint8 slot, uint8 spellSlot)
{
    CapturedGuardianData* data = player->CustomData.Get<CapturedGuardianData>("CapturedGuardian");
    if (!data || slot >= MAX_GUARDIAN_SLOTS)
        return;

    GuardianSlotData& slotData = data->slots[slot];
    slotData.signalSlot = spellSlot < MAX_GUARDIAN_SPELLS ? spellSlot : GUARDIAN_NO_SIGNAL_SLOT;
    SaveGuardianSlotToDb(player, &slotData, slot);
    SendGuardianResonance(player, slot, slotData);
}

void SendCapturedGuardianAddonMessage(Player* player, std::string const& payload)
{
    SendCaptureAddonMessage(player, std::string(ADDON_PREFIX) + "\t" + payload);
}

void StartCapturedGuardianCooldown(Creature* guardian, uint32 spellId, uint32 minMs)
{
    if (CapturedGuardianAI* ai = dynamic_cast<CapturedGuardianAI*>(guardian->AI()))
        ai->StartSignalCooldown(spellId, minMs);
}

static GuardianSlotData* FindGuardianSlot(Unit const* unit)
{
    Player* owner = GetCapturedGuardianOwner(unit);
    if (!owner)
        return nullptr;

    CapturedGuardianAI const* ai = static_cast<CapturedGuardianAI const*>(unit->ToCreature()->AI());
    CapturedGuardianData* data = owner->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");
    uint8 slotIdx = ai->GetSlotIndex();
    if (slotIdx >= MAX_GUARDIAN_SLOTS)
        return nullptr;

    return &data->slots[slotIdx];
}

class CaptureGuardianUnitScript : public UnitScript
{
public:
    CaptureGuardianUnitScript() : UnitScript("CaptureGuardianUnitScript", true, {
        UNITHOOK_MODIFY_MELEE_DAMAGE,
        UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN,
        UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK,
        UNITHOOK_ON_BEFORE_ROLL_MELEE_OUTCOME_AGAINST
    }) {}

    // Melee damage: attacker is guardian → add bonus
    void ModifyMeleeDamage(Unit* /*target*/, Unit* attacker, uint32& damage) override
    {
        GuardianSlotData* slot = FindGuardianSlot(attacker);
        if (!slot)
            return;

        CapturedGuardianAI const* ai = dynamic_cast<CapturedGuardianAI const*>(attacker->ToCreature()->AI());
        float ap = (ai && ai->IsRangedDps()) ? GetBonusRangedAP(*slot) : GetBonusMeleeAP(*slot);
        float flatBonus = ap / 14.0f + slot->bonusWeaponDmg;
        if (flatBonus > 0.0f)
            damage += static_cast<uint32>(flatBonus);
    }

    // Spell damage: if attacker is guardian → add spell power bonus
    void ModifySpellDamageTaken(Unit* /*target*/, Unit* attacker, int32& damage, SpellInfo const* /*spellInfo*/) override
    {
        GuardianSlotData* slot = FindGuardianSlot(attacker);
        if (!slot)
            return;

        float sp = GetBonusSpellPower(*slot);
        float flatBonus = sp * 0.3f; // average spell coefficient
        if (flatBonus > 0.0f)
            damage += static_cast<int32>(flatBonus);
    }

    // Periodic (DoT) damage: if attacker is guardian → add spell power bonus
    void ModifyPeriodicDamageAurasTick(Unit* /*target*/, Unit* attacker, uint32& damage, SpellInfo const* /*spellInfo*/) override
    {
        GuardianSlotData* slot = FindGuardianSlot(attacker);
        if (!slot)
            return;

        float sp = GetBonusSpellPower(*slot);
        float flatBonus = sp * 0.1f; // lower coefficient for DoTs
        if (flatBonus > 0.0f)
            damage += static_cast<uint32>(flatBonus);
    }

    // Melee outcome: adjust crit/dodge/parry/block chances
    void OnBeforeRollMeleeOutcomeAgainst(Unit const* attacker, Unit const* victim,
        WeaponAttackType /*attType*/, int32& /*attackerMaxSkillValueForLevel*/,
        int32& /*victimMaxSkillValueForLevel*/, int32& /*attackerWeaponSkill*/,
        int32& /*victimDefenseSkill*/, int32& crit_chance, int32& /*miss_chance*/,
        int32& dodge_chance, int32& parry_chance, int32& block_chance) override
    {
        // If attacker is a guardian: boost crit chance
        GuardianSlotData* attackerSlot = FindGuardianSlot(attacker);
        if (attackerSlot)
        {
            float critPct = GetBonusCritPct(*attackerSlot);
            crit_chance += static_cast<int32>(critPct * 100.0f); // units are 0.01%
        }

        // If victim is a guardian: boost dodge/parry/block chance
        GuardianSlotData* victimSlot = FindGuardianSlot(victim);
        if (victimSlot)
        {
            float dodgePct = GetBonusDodgePct(*victimSlot);
            dodge_chance += static_cast<int32>(dodgePct * 100.0f);

            float parryPct = GetBonusParryPct(*victimSlot);
            parry_chance += static_cast<int32>(parryPct * 100.0f);

            float blockPct = GetBonusBlockPct(*victimSlot);
            block_chance += static_cast<int32>(blockPct * 100.0f);
        }
    }
};

// ============================================================================
// Tame Beast aura (spell 1515) applied directly to the capture target via
// AddAura. AURA_REMOVE_BY_EXPIRE = player survived 10 seconds → capture.
// Anything else (caster died, creature evaded) → failure.
// ============================================================================

class spell_creature_capture_channel : public AuraScript
{
    PrepareAuraScript(spell_creature_capture_channel);

    void OnApply(AuraEffect const* /*aurEff*/, AuraEffectHandleModes /*mode*/)
    {
        Unit* caster = GetCaster();
        if (!caster || !caster->IsPlayer())
            return;
        ChatHandler(caster->ToPlayer()->GetSession()).PSendSysMessage(
            "|cff00ff00[Capture]|r Channeling — survive 10 seconds!");
    }

    void OnRemove(AuraEffect const* /*aurEff*/, AuraEffectHandleModes /*mode*/)
    {
        Unit* caster = GetCaster();
        if (!caster || !caster->IsPlayer())
            return;

        Player* player = caster->ToPlayer();
        auto* data = player->CustomData.GetDefault<CapturedGuardianData>("CapturedGuardian");

        uint8 slot = data->pendingCaptureSlot;
        data->pendingCaptureTarget = ObjectGuid::Empty;
        data->pendingCaptureSlot   = 0;

        Creature* target = GetTarget()->ToCreature();

        if (GetTargetApplication()->GetRemoveMode() == AURA_REMOVE_BY_EXPIRE)
        {
            if (target)
                DoCapture(player, target, slot);
        }
        else
        {
            if (target)
                target->AI()->EnterEvadeMode();
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cffff0000[Capture]|r Capture failed!");
        }
    }

    void Register() override
    {
        OnEffectApply     += AuraEffectApplyFn (spell_creature_capture_channel::OnApply,  EFFECT_0, SPELL_AURA_DUMMY, AURA_EFFECT_HANDLE_REAL);
        AfterEffectRemove += AuraEffectRemoveFn(spell_creature_capture_channel::OnRemove, EFFECT_0, SPELL_AURA_DUMMY, AURA_EFFECT_HANDLE_REAL);
    }
};

// ============================================================================
// Registration
// ============================================================================

void AddSC_mod_creature_capture()
{
    new CreatureCaptureCommandScript();
    new CreatureCapturePlayerScript();
    new CreatureCaptureWorldScript();
    new TesseractItemScript();
    new CaptureGuardianGossipScript();
    new CaptureGuardianUnitScript();
    RegisterSpellScript(spell_creature_capture_channel);
}
