/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 */

#include "Resonance.h"
#include "Config.h"
#include "Creature.h"
#include "Log.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Timer.h"
#include "Unit.h"

#include <algorithm>
#include <vector>

namespace
{
    // Buildup added per event, out of 100 to fill a gauge.
    constexpr float BUILD_DIRECT       = 34.0f;
    constexpr float BUILD_PERIODIC     = 12.0f;
    constexpr float BUILD_AURA_ONLY    = 34.0f; // damage-free debuffs (curses, slows) count as one direct hit
    constexpr float BUILD_MELEE_SWING  = 8.0f;
    constexpr float BUILD_FULL         = 100.0f;

    constexpr uint32 BUILDUP_DECAY_MS    = 6000;  // a gauge with no contribution for this long empties
    constexpr uint32 ELEMENT_DURATION_MS = 8000;
    constexpr uint32 CONTROL_DURATION_MS = 3000;
    constexpr uint32 EXPOSED_DURATION_MS = 6000;
    constexpr uint32 TEAM_DURATION_MS    = 8000;
    constexpr uint32 DR_WINDOW_MS        = 18000;
    constexpr uint32 TARGET_IDLE_MS      = 20000; // longer than any status lasts
    constexpr uint32 PRUNE_INTERVAL_MS   = 5000;

    // Crowd control gets diminishing returns: each repeat within DR_WINDOW_MS halves duration, the third is ignored.
    constexpr uint32 DR_STATUS_MASK = ResonanceBit(RESONANCE_STAGGER) | ResonanceBit(RESONANCE_PINNED)
        | ResonanceBit(RESONANCE_AIRBORNE) | ResonanceBit(RESONANCE_TERROR) | ResonanceBit(RESONANCE_MUTED);
    constexpr uint8 DR_IMMUNE_AFTER = 2;

    ResonanceConfig s_config;
    std::vector<ResonanceSpellProfile> s_profiles;
    ResonanceSpellProfile const s_emptyProfile;

    uint32 ControlDuration(ResonanceStatus status)
    {
        switch (status)
        {
            case RESONANCE_EXPOSED: return EXPOSED_DURATION_MS;
            default:                return CONTROL_DURATION_MS;
        }
    }

    bool IsBossTarget(Unit const* target)
    {
        Creature const* creature = target->ToCreature();
        return creature && (creature->isWorldBoss() || creature->IsDungeonBoss());
    }

    // Value-signed aura checks: the same aura type is a debuff or a buff depending on the amount's sign.
    bool AuraAmountPositive(SpellEffectInfo const& eff) { return eff.CalcValue() > 0; }
    bool AuraAmountNegative(SpellEffectInfo const& eff) { return eff.CalcValue() < 0; }

    bool HasPeriodicDamage(SpellInfo const* spellInfo)
    {
        return spellInfo->HasAura(SPELL_AURA_PERIODIC_DAMAGE)
            || spellInfo->HasAura(SPELL_AURA_PERIODIC_DAMAGE_PERCENT)
            || spellInfo->HasAura(SPELL_AURA_PERIODIC_LEECH);
    }

    bool HasWeaponDamage(SpellInfo const* spellInfo)
    {
        return spellInfo->HasEffect(SPELL_EFFECT_WEAPON_DAMAGE)
            || spellInfo->HasEffect(SPELL_EFFECT_WEAPON_DAMAGE_NOSCHOOL)
            || spellInfo->HasEffect(SPELL_EFFECT_WEAPON_PERCENT_DAMAGE)
            || spellInfo->HasEffect(SPELL_EFFECT_NORMALIZED_WEAPON_DMG);
    }

    uint32 MechanicControlMask(uint32 mechanic)
    {
        switch (mechanic)
        {
            case MECHANIC_STUN:
            case MECHANIC_KNOCKOUT:
            case MECHANIC_SAPPED:
            case MECHANIC_POLYMORPH:
            case MECHANIC_SHACKLE:
            case MECHANIC_BANISH:
                return ResonanceBit(RESONANCE_STAGGER);
            case MECHANIC_ROOT:
                return ResonanceBit(RESONANCE_PINNED);
            case MECHANIC_FEAR:
            case MECHANIC_HORROR:
            case MECHANIC_CHARM:
                return ResonanceBit(RESONANCE_TERROR);
            case MECHANIC_SILENCE:
            case MECHANIC_INTERRUPT:
            case MECHANIC_DISARM:
                return ResonanceBit(RESONANCE_MUTED);
            default:
                return 0;
        }
    }

    uint32 MechanicElementMask(uint32 mechanic)
    {
        switch (mechanic)
        {
            case MECHANIC_SNARE:
            case MECHANIC_DAZE:
                return ResonanceBit(RESONANCE_CHILL);
            case MECHANIC_BLEED:
                return ResonanceBit(RESONANCE_BLEED);
            case MECHANIC_INFECTED:
                return ResonanceBit(RESONANCE_BLIGHT);
            default:
                return 0;
        }
    }

    // Statuses an aura effect applies to a hostile target.
    void ClassifyHostileAura(SpellEffectInfo const& eff, ResonanceSpellProfile& profile)
    {
        switch (eff.ApplyAuraName)
        {
            case SPELL_AURA_MOD_STUN:
                profile.auraControlMask |= ResonanceBit(RESONANCE_STAGGER);
                break;
            case SPELL_AURA_MOD_ROOT:
                profile.auraControlMask |= ResonanceBit(RESONANCE_PINNED);
                break;
            case SPELL_AURA_MOD_FEAR:
            case SPELL_AURA_MOD_CONFUSE:
                profile.auraControlMask |= ResonanceBit(RESONANCE_TERROR);
                break;
            case SPELL_AURA_MOD_SILENCE:
            case SPELL_AURA_MOD_PACIFY:
            case SPELL_AURA_MOD_PACIFY_SILENCE:
                profile.auraControlMask |= ResonanceBit(RESONANCE_MUTED);
                break;
            case SPELL_AURA_MOD_TAUNT:
                profile.auraControlMask |= ResonanceBit(RESONANCE_DISTRACTED);
                break;
            case SPELL_AURA_MOD_DECREASE_SPEED:
                profile.elementMask |= ResonanceBit(RESONANCE_CHILL);
                break;
            case SPELL_AURA_PERIODIC_LEECH:
                profile.elementMask |= ResonanceBit(RESONANCE_BLIGHT);
                break;
            case SPELL_AURA_PERIODIC_MANA_LEECH:
                profile.elementMask |= ResonanceBit(RESONANCE_FLUX);
                break;
            case SPELL_AURA_MOD_DAMAGE_TAKEN:
            case SPELL_AURA_MOD_DAMAGE_PERCENT_TAKEN:
                if (AuraAmountPositive(eff))
                    profile.auraControlMask |= ResonanceBit(RESONANCE_EXPOSED);

                break;
            case SPELL_AURA_MOD_STAT:
            case SPELL_AURA_MOD_ATTACKSPEED:
            case SPELL_AURA_MOD_MELEE_HASTE:
            case SPELL_AURA_MOD_MELEE_RANGED_HASTE:
            case SPELL_AURA_HASTE_SPELLS:
            case SPELL_AURA_MOD_CASTING_SPEED_NOT_STACK:
                if (AuraAmountNegative(eff))
                    profile.auraControlMask |= ResonanceBit(RESONANCE_EXPOSED);

                break;
            case SPELL_AURA_MOD_RESISTANCE:
            case SPELL_AURA_MOD_RESISTANCE_PCT:
                if (AuraAmountNegative(eff))
                {
                    // Armor shred is a Break source; lowered magic resistance makes the target Exposed
                    if (eff.MiscValue & SPELL_SCHOOL_MASK_NORMAL)
                        profile.elementMask |= ResonanceBit(RESONANCE_BREAK);
                    else
                        profile.auraControlMask |= ResonanceBit(RESONANCE_EXPOSED);
                }
                break;
            default:
                break;
        }
    }

    // Statuses an aura effect applies to a team member.
    void ClassifyTeamAura(SpellEffectInfo const& eff, ResonanceSpellProfile& profile)
    {
        switch (eff.ApplyAuraName)
        {
            case SPELL_AURA_SCHOOL_ABSORB:
            case SPELL_AURA_SPLIT_DAMAGE_PCT:
                profile.auraTeamMask |= ResonanceBit(RESONANCE_TEAM_WARD);
                break;
            case SPELL_AURA_MOD_DAMAGE_PERCENT_TAKEN:
                if (AuraAmountNegative(eff))
                    profile.auraTeamMask |= ResonanceBit(RESONANCE_TEAM_WARD);

                break;
            case SPELL_AURA_MOD_MELEE_HASTE:
            case SPELL_AURA_MOD_MELEE_RANGED_HASTE:
            case SPELL_AURA_HASTE_SPELLS:
            case SPELL_AURA_MOD_CASTING_SPEED_NOT_STACK:
            case SPELL_AURA_MOD_DAMAGE_PERCENT_DONE:
            case SPELL_AURA_MOD_POWER_REGEN:
                if (AuraAmountPositive(eff))
                    profile.auraTeamMask |= ResonanceBit(RESONANCE_TEAM_FERVOR);

                break;
            default:
                break;
        }
    }

    // Element statuses from the spell's school(s). Multi-school spells (Frostfire, Shadowflame) build each one.
    uint32 SchoolElementMask(SpellInfo const* spellInfo, bool periodicDamage)
    {
        uint32 mask = 0;
        uint32 const school = spellInfo->SchoolMask;

        if (school & SPELL_SCHOOL_MASK_FIRE)
            mask |= ResonanceBit(RESONANCE_BURN);

        if (school & SPELL_SCHOOL_MASK_FROST)
            mask |= ResonanceBit(RESONANCE_CHILL);

        if (school & SPELL_SCHOOL_MASK_NATURE)
            mask |= ResonanceBit(periodicDamage ? RESONANCE_POISON : RESONANCE_SHOCK);

        if (school & SPELL_SCHOOL_MASK_SHADOW)
            mask |= ResonanceBit(RESONANCE_BLIGHT);

        if (school & SPELL_SCHOOL_MASK_ARCANE)
            mask |= ResonanceBit(RESONANCE_FLUX);

        if (school & SPELL_SCHOOL_MASK_HOLY)
            mask |= ResonanceBit(RESONANCE_RADIANCE);

        if (school & SPELL_SCHOOL_MASK_NORMAL)
            mask |= ResonanceBit(periodicDamage ? RESONANCE_BLEED : RESONANCE_BREAK);

        return mask;
    }

    ResonanceSpellProfile BuildProfile(SpellInfo const* spellInfo)
    {
        ResonanceSpellProfile profile;

        bool const periodicDamage = HasPeriodicDamage(spellInfo);
        profile.dealsDamage = periodicDamage || HasWeaponDamage(spellInfo)
            || spellInfo->HasEffect(SPELL_EFFECT_SCHOOL_DAMAGE)
            || spellInfo->HasEffect(SPELL_EFFECT_HEALTH_LEECH)
            || spellInfo->HasEffect(SPELL_EFFECT_ENVIRONMENTAL_DAMAGE);
        profile.affectsArea = spellInfo->IsAffectingArea();

        // Spells with no damage or harmful aura (pure buffs) have no school element to build
        uint32 const schoolMask = spellInfo->IsPositive() ? 0 : SchoolElementMask(spellInfo, periodicDamage);
        profile.elementMask |= schoolMask;
        if (schoolMask & (schoolMask - 1))
            profile.multiSchoolMask = schoolMask;

        if (HasWeaponDamage(spellInfo))
            profile.elementMask |= ResonanceBit(RESONANCE_BREAK);

        switch (spellInfo->Dispel)
        {
            case DISPEL_POISON:
                profile.elementMask |= ResonanceBit(RESONANCE_POISON);
                break;
            case DISPEL_CURSE:
            case DISPEL_DISEASE:
                profile.elementMask |= ResonanceBit(RESONANCE_BLIGHT);
                break;
            default:
                break;
        }

        bool hasAuraEffect = false;
        for (SpellEffectInfo const& eff : spellInfo->Effects)
        {
            if (!eff.IsEffect())
                continue;

            if (eff.IsAura())
            {
                hasAuraEffect = true;
                profile.auraControlMask |= MechanicControlMask(eff.Mechanic);
                profile.elementMask |= MechanicElementMask(eff.Mechanic);

                if (spellInfo->IsPositiveEffect(eff.EffectIndex))
                    ClassifyTeamAura(eff, profile);
                else
                    ClassifyHostileAura(eff, profile);

                continue;
            }

            profile.castControlMask |= MechanicControlMask(eff.Mechanic);
            profile.elementMask |= MechanicElementMask(eff.Mechanic);

            switch (eff.Effect)
            {
                case SPELL_EFFECT_KNOCK_BACK:
                case SPELL_EFFECT_KNOCK_BACK_DEST:
                case SPELL_EFFECT_PULL_TOWARDS:
                    profile.castControlMask |= ResonanceBit(RESONANCE_AIRBORNE);
                    break;
                case SPELL_EFFECT_INTERRUPT_CAST:
                    profile.castControlMask |= ResonanceBit(RESONANCE_MUTED);
                    break;
                case SPELL_EFFECT_DISPEL:
                    // Stripping an enemy's buffs exposes it; cleansing an ally wards it
                    if (spellInfo->IsPositiveEffect(eff.EffectIndex))
                        profile.castTeamMask |= ResonanceBit(RESONANCE_TEAM_WARD);
                    else
                        profile.castControlMask |= ResonanceBit(RESONANCE_EXPOSED);

                    break;
                case SPELL_EFFECT_HEALTH_LEECH:
                    profile.elementMask |= ResonanceBit(RESONANCE_BLIGHT);
                    break;
                case SPELL_EFFECT_POWER_BURN:
                case SPELL_EFFECT_POWER_DRAIN:
                    profile.elementMask |= ResonanceBit(RESONANCE_FLUX);
                    break;
                default:
                    break;
            }
        }

        // A spell-level mechanic belongs to its aura if it has one, otherwise to its cast
        if (hasAuraEffect)
            profile.auraControlMask |= MechanicControlMask(spellInfo->Mechanic);
        else
            profile.castControlMask |= MechanicControlMask(spellInfo->Mechanic);

        profile.elementMask |= MechanicElementMask(spellInfo->Mechanic);

        return profile;
    }

    float BuildAmount(ResonanceHit hit)
    {
        switch (hit)
        {
            case ResonanceHit::Direct:   return BUILD_DIRECT;
            case ResonanceHit::Periodic: return BUILD_PERIODIC;
            default:                     return BUILD_AURA_ONLY;
        }
    }

    // Adds buildup to a gauge; returns true when it filled and the gauge was emptied.
    bool AddBuildup(float& buildup, uint32& lastBuildMs, float amount, uint32 nowMs)
    {
        if (nowMs - lastBuildMs > BUILDUP_DECAY_MS)
            buildup = 0.0f;

        lastBuildMs = nowMs;
        buildup += amount;
        if (buildup < BUILD_FULL)
            return false;

        buildup = 0.0f;
        return true;
    }
}

char const* ResonanceStatusName(ResonanceStatus status)
{
    static char const* const names[RESONANCE_STATUS_COUNT] =
    {
        "Burn", "Chill", "Shock", "Poison", "Bleed", "Blight", "Flux", "Radiance", "Break",
        "Stagger", "Pinned", "Airborne", "Terror", "Muted", "Exposed", "Distracted"
    };
    return status < RESONANCE_STATUS_COUNT ? names[status] : "Unknown";
}

char const* ResonanceTeamStatusName(ResonanceTeamStatus status)
{
    static char const* const names[RESONANCE_TEAM_STATUS_COUNT] = { "Recovery", "Ward", "Fervor" };
    return status < RESONANCE_TEAM_STATUS_COUNT ? names[status] : "Unknown";
}

void BuildResonanceSpellProfiles()
{
    uint32 const count = sSpellMgr->GetSpellInfoStoreSize();
    s_profiles.assign(count, ResonanceSpellProfile());

    uint32 tagged = 0;
    for (uint32 id = 0; id < count; ++id)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(id);
        if (!spellInfo)
            continue;

        ResonanceSpellProfile& profile = s_profiles[id];
        profile = BuildProfile(spellInfo);
        if (profile.elementMask || profile.auraControlMask || profile.castControlMask || profile.auraTeamMask
            || profile.castTeamMask)
            ++tagged;
    }

    LOG_INFO("module", ">> Creature Capture: built resonance tags for {} spells", tagged);
}

ResonanceSpellProfile const& GetResonanceSpellProfile(SpellInfo const* spellInfo)
{
    if (!spellInfo || spellInfo->Id >= s_profiles.size())
        return s_emptyProfile;

    return s_profiles[spellInfo->Id];
}

void ResonanceConfig::Load()
{
    auto loadPct = [](char const* name, uint32 def)
    {
        uint32 value = sConfigMgr->GetOption<uint32>(name, def);
        if (value < 1 || value > 100)
        {
            LOG_ERROR("module", "{} = {} is out of range (1-100), using default {}", name, value, def);
            return def;
        }

        return value;
    };

    enabled = sConfigMgr->GetOption<bool>("CreatureCapture.Resonance.Enable", true);
    ownerSpellsCount = sConfigMgr->GetOption<bool>("CreatureCapture.Resonance.OwnerSpellsCount", true);
    aoeBuildPct = loadPct("CreatureCapture.Resonance.AoeBuildPct", 40);
    multiSchoolPct = loadPct("CreatureCapture.Resonance.MultiSchoolPct", 60);
    bossBuildPct = loadPct("CreatureCapture.Resonance.BossBuildPct", 50);
}

void LoadResonanceConfig()
{
    s_config.Load();
}

ResonanceConfig const& GetResonanceConfig()
{
    return s_config;
}

uint32 ResonanceNowMs()
{
    return getMSTime();
}

float ResonanceTargetState::GetBuildup(ResonanceStatus status, uint32 nowMs) const
{
    return nowMs - lastBuildMs[status] > BUILDUP_DECAY_MS ? 0.0f : buildup[status];
}

float ResonanceTeamData::GetTeamBuildup(ResonanceTeamStatus status, uint32 nowMs) const
{
    return nowMs - TeamLastBuildMs[status] > BUILDUP_DECAY_MS ? 0.0f : TeamBuildup[status];
}

ResonanceTargetState& ResonanceTeamData::TouchTarget(Unit* target, uint32 nowMs)
{
    Prune(nowMs);
    ResonanceTargetState& state = Targets[target->GetGUID()];
    state.lastTouchMs = nowMs;
    return state;
}

ResonanceTargetState const* ResonanceTeamData::GetTarget(ObjectGuid guid) const
{
    auto itr = Targets.find(guid);
    return itr != Targets.end() ? &itr->second : nullptr;
}

void ResonanceTeamData::Prune(uint32 nowMs)
{
    if (nowMs - _lastPruneMs < PRUNE_INTERVAL_MS)
        return;

    _lastPruneMs = nowMs;
    for (auto itr = Targets.begin(); itr != Targets.end();)
    {
        if (nowMs - itr->second.lastTouchMs > TARGET_IDLE_MS)
            itr = Targets.erase(itr);
        else
            ++itr;
    }
}

void ResonanceTeamData::RecordHostileSpell(Unit* target, SpellInfo const* spellInfo, ResonanceHit hit, uint32 nowMs)
{
    ResonanceSpellProfile const& profile = GetResonanceSpellProfile(spellInfo);

    uint32 elementMask = 0;
    uint32 controlMask = 0;
    switch (hit)
    {
        case ResonanceHit::Direct:
        case ResonanceHit::Periodic:
            elementMask = profile.elementMask;
            break;
        case ResonanceHit::AuraApplied:
            controlMask = profile.auraControlMask;
            // Damaging spells already build their elements through their hits
            if (!profile.dealsDamage)
                elementMask = profile.elementMask;

            break;
        case ResonanceHit::Cast:
            controlMask = profile.castControlMask;
            break;
    }

    if (!elementMask && !controlMask)
        return;

    ResonanceConfig const& config = GetResonanceConfig();
    ResonanceTargetState& state = TouchTarget(target, nowMs);

    float amount = BuildAmount(hit);
    if (profile.affectsArea)
        amount = amount * config.aoeBuildPct / 100.0f;

    if (IsBossTarget(target))
        amount = amount * config.bossBuildPct / 100.0f;

    float const multiSchoolAmount = amount * config.multiSchoolPct / 100.0f;
    for (uint8 i = 0; i < RESONANCE_STATUS_COUNT; ++i)
    {
        uint32 const bit = ResonanceBit(i);
        if (elementMask & bit)
        {
            float const add = (profile.multiSchoolMask & bit) ? multiSchoolAmount : amount;
            if (AddBuildup(state.buildup[i], state.lastBuildMs[i], add, nowMs))
                state.activeUntilMs[i] = nowMs + ELEMENT_DURATION_MS;
        }

        if (!(controlMask & bit))
            continue;

        uint32 duration = ControlDuration(ResonanceStatus(i));
        if (DR_STATUS_MASK & bit)
        {
            if (nowMs > state.drResetMs[i])
                state.drCount[i] = 0;

            if (state.drCount[i] >= DR_IMMUNE_AFTER)
                continue;

            duration >>= state.drCount[i];
            ++state.drCount[i];
            state.drResetMs[i] = nowMs + DR_WINDOW_MS;
        }

        state.activeUntilMs[i] = std::max(state.activeUntilMs[i], nowMs + duration);
    }
}

void ResonanceTeamData::RecordHostileMelee(Unit* target, uint32 nowMs)
{
    ResonanceTargetState& state = TouchTarget(target, nowMs);

    float amount = BUILD_MELEE_SWING;
    if (IsBossTarget(target))
        amount = amount * GetResonanceConfig().bossBuildPct / 100.0f;

    if (AddBuildup(state.buildup[RESONANCE_BREAK], state.lastBuildMs[RESONANCE_BREAK], amount, nowMs))
        state.activeUntilMs[RESONANCE_BREAK] = nowMs + ELEMENT_DURATION_MS;
}

void ResonanceTeamData::RecordTeamSpell(SpellInfo const* spellInfo, ResonanceHit hit, uint32 nowMs)
{
    ResonanceSpellProfile const& profile = GetResonanceSpellProfile(spellInfo);
    uint32 const mask = hit == ResonanceHit::Cast ? profile.castTeamMask
                      : hit == ResonanceHit::AuraApplied ? profile.auraTeamMask : 0;

    for (uint8 i = 0; i < RESONANCE_TEAM_STATUS_COUNT; ++i)
        if (mask & ResonanceBit(i))
            TeamActiveUntilMs[i] = nowMs + TEAM_DURATION_MS;
}

void ResonanceTeamData::RecordTeamHeal(ResonanceHit hit, uint32 nowMs)
{
    float const amount = hit == ResonanceHit::Periodic ? BUILD_PERIODIC : BUILD_DIRECT;
    if (AddBuildup(TeamBuildup[RESONANCE_TEAM_RECOVERY], TeamLastBuildMs[RESONANCE_TEAM_RECOVERY], amount, nowMs))
        TeamActiveUntilMs[RESONANCE_TEAM_RECOVERY] = nowMs + TEAM_DURATION_MS;
}
