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

    constexpr float AMPLIFIER_BONUS = 0.25f; // Exposed on the target, Fervor on the team: +25% each
    constexpr float BOSS_GATE = 0.5f;        // Signal strength against a boss whose Break is not active
    constexpr uint32 SUPERCONDUCT_DURATION_MS = 6000;
    constexpr uint32 PENANCE_DURATION_MS = 4000;
    constexpr uint32 SECOND_WIND_DURATION_MS = 6000;
    constexpr uint32 BASTION_DURATION_MS = 6000;
    constexpr uint32 HEAL_POOL_WINDOW_MS = 8000; // the Smite pool empties after this long without team healing
    constexpr float ECLIPSE_STEP = 0.1f;     // Eclipse: +10% per chain link
    constexpr float PRISMATIC_STEP = 0.2f;   // Prismatic: +20% per distinct element consumed
    constexpr uint8 PRISMATIC_CAP = 3;

    constexpr ResonanceStatus NO_STATUS = RESONANCE_STATUS_COUNT;
    constexpr ResonanceTeamStatus NO_TEAM_STATUS = RESONANCE_TEAM_STATUS_COUNT;

    // Reaction table (PLAN section 4). Order matters: the first route a Signal can fire wins.
    constexpr ResonanceRoute ROUTES[] =
    {
        { RESONANCE_SIGNAL_PHYSICAL, ResonanceTrigger::Status, RESONANCE_CHILL,
          RESONANCE_REACTION_SHATTER, RESONANCE_BLEED, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_PHYSICAL, ResonanceTrigger::Status, RESONANCE_STAGGER,
          RESONANCE_REACTION_CRUSH, RESONANCE_BREAK, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_PHYSICAL, ResonanceTrigger::Status, RESONANCE_DISTRACTED,
          RESONANCE_REACTION_AMBUSH, RESONANCE_BLEED, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_PHYSICAL, ResonanceTrigger::Status, RESONANCE_RADIANCE,
          RESONANCE_REACTION_NOVA, RESONANCE_EXPOSED, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_FIRE, ResonanceTrigger::Status, RESONANCE_POISON,
          RESONANCE_REACTION_COMBUST, RESONANCE_BURN, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_FIRE, ResonanceTrigger::Status, RESONANCE_BLEED,
          RESONANCE_REACTION_CAUTERIZE, RESONANCE_BURN, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_FIRE, ResonanceTrigger::Status, RESONANCE_FLUX,
          RESONANCE_REACTION_FLARE, RESONANCE_BURN, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_FROST, ResonanceTrigger::Status, RESONANCE_BURN,
          RESONANCE_REACTION_THERMAL_SHOCK, RESONANCE_CHILL, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_FROST, ResonanceTrigger::Status, RESONANCE_AIRBORNE,
          RESONANCE_REACTION_FLASH_FREEZE, RESONANCE_STAGGER, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_FROST, ResonanceTrigger::Status, RESONANCE_SHOCK,
          RESONANCE_REACTION_SUPERCONDUCT, RESONANCE_EXPOSED, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_NATURE, ResonanceTrigger::Status, RESONANCE_CHILL,
          RESONANCE_REACTION_CONDUCT, RESONANCE_SHOCK, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_NATURE, ResonanceTrigger::Status, RESONANCE_PINNED,
          RESONANCE_REACTION_OVERGROWTH, RESONANCE_POISON, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_NATURE, ResonanceTrigger::Status, RESONANCE_AIRBORNE,
          RESONANCE_REACTION_SKYBOLT, RESONANCE_SHOCK, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_SHADOW, ResonanceTrigger::Status, RESONANCE_TERROR,
          RESONANCE_REACTION_NIGHTMARE, RESONANCE_BLIGHT, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_SHADOW, ResonanceTrigger::Status, RESONANCE_BLEED,
          RESONANCE_REACTION_HEMORRHAGE, RESONANCE_BLIGHT, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_SHADOW, ResonanceTrigger::Status, RESONANCE_RADIANCE,
          RESONANCE_REACTION_ECLIPSE, RESONANCE_MUTED, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_SHADOW, ResonanceTrigger::Status, RESONANCE_BREAK,
          RESONANCE_REACTION_RUIN, RESONANCE_BLIGHT, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_ARCANE, ResonanceTrigger::Status, RESONANCE_MUTED,
          RESONANCE_REACTION_OVERLOAD, RESONANCE_FLUX, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_ARCANE, ResonanceTrigger::Status, RESONANCE_BREAK,
          RESONANCE_REACTION_FRACTURE, RESONANCE_EXPOSED, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_ARCANE, ResonanceTrigger::AnyElement, 0,
          RESONANCE_REACTION_PRISMATIC, RESONANCE_FLUX, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_HOLY, ResonanceTrigger::Status, RESONANCE_BLIGHT,
          RESONANCE_REACTION_PURGE, RESONANCE_RADIANCE, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_HOLY, ResonanceTrigger::Status, RESONANCE_BURN,
          RESONANCE_REACTION_EXORCISED, RESONANCE_RADIANCE, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_HOLY, ResonanceTrigger::Status, RESONANCE_STAGGER,
          RESONANCE_REACTION_PENANCE, RESONANCE_RADIANCE, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_HOLY, ResonanceTrigger::TeamStatus, RESONANCE_TEAM_RECOVERY,
          RESONANCE_REACTION_SMITE, NO_STATUS, RESONANCE_TEAM_WARD },
        { RESONANCE_SIGNAL_HEAL, ResonanceTrigger::Status, RESONANCE_BREAK,
          RESONANCE_REACTION_SECOND_WIND, NO_STATUS, RESONANCE_TEAM_RECOVERY },
        { RESONANCE_SIGNAL_HEAL, ResonanceTrigger::Chain, 2,
          RESONANCE_REACTION_ENCORE, NO_STATUS, RESONANCE_TEAM_WARD },
        { RESONANCE_SIGNAL_ABSORB, ResonanceTrigger::TeamStatus, RESONANCE_TEAM_WARD,
          RESONANCE_REACTION_BULWARK, RESONANCE_STAGGER, NO_TEAM_STATUS },
        { RESONANCE_SIGNAL_ABSORB, ResonanceTrigger::Status, RESONANCE_BREAK,
          RESONANCE_REACTION_BASTION, NO_STATUS, RESONANCE_TEAM_WARD },
    };

    ResonanceConfig s_config;
    std::vector<ResonanceSpellProfile> s_profiles;
    ResonanceSpellProfile const s_emptyProfile;

    uint32 StatusDuration(ResonanceStatus status)
    {
        if (IsElementStatus(status))
            return ELEMENT_DURATION_MS;

        return status == RESONANCE_EXPOSED ? EXPOSED_DURATION_MS : CONTROL_DURATION_MS;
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

    uint32 SignalKindMask(SpellInfo const* spellInfo, bool dealsDamage)
    {
        uint32 mask = 0;
        if (dealsDamage && !spellInfo->IsPositive())
        {
            uint32 const school = spellInfo->SchoolMask;
            if (school & SPELL_SCHOOL_MASK_NORMAL)
                mask |= ResonanceBit(RESONANCE_SIGNAL_PHYSICAL);

            if (school & SPELL_SCHOOL_MASK_FIRE)
                mask |= ResonanceBit(RESONANCE_SIGNAL_FIRE);

            if (school & SPELL_SCHOOL_MASK_FROST)
                mask |= ResonanceBit(RESONANCE_SIGNAL_FROST);

            if (school & SPELL_SCHOOL_MASK_NATURE)
                mask |= ResonanceBit(RESONANCE_SIGNAL_NATURE);

            if (school & SPELL_SCHOOL_MASK_SHADOW)
                mask |= ResonanceBit(RESONANCE_SIGNAL_SHADOW);

            if (school & SPELL_SCHOOL_MASK_ARCANE)
                mask |= ResonanceBit(RESONANCE_SIGNAL_ARCANE);

            if (school & SPELL_SCHOOL_MASK_HOLY)
                mask |= ResonanceBit(RESONANCE_SIGNAL_HOLY);
        }

        if (spellInfo->HasEffect(SPELL_EFFECT_HEAL) || spellInfo->HasAura(SPELL_AURA_PERIODIC_HEAL))
            mask |= ResonanceBit(RESONANCE_SIGNAL_HEAL);

        if (spellInfo->HasAura(SPELL_AURA_SCHOOL_ABSORB))
            mask |= ResonanceBit(RESONANCE_SIGNAL_ABSORB);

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
        if (!spellInfo->IsPassive())
            profile.signalKindMask = SignalKindMask(spellInfo, profile.dealsDamage);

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

    // Strength a reaction adds on top of the Signal multiplier. Reactions not listed do their work through an extra
    // effect when the Signal hits instead (ResonanceReactions.cpp).
    float ReactionFactor(ResonanceReaction reaction, uint8 chain, uint8 consumedElements)
    {
        switch (reaction)
        {
            case RESONANCE_REACTION_SHATTER:       return 1.5f; // stands in for a guaranteed crit
            case RESONANCE_REACTION_AMBUSH:        return 1.5f;
            case RESONANCE_REACTION_FLARE:         return 1.35f;
            case RESONANCE_REACTION_THERMAL_SHOCK: return 1.75f;
            case RESONANCE_REACTION_NIGHTMARE:     return 1.4f;
            case RESONANCE_REACTION_PURGE:         return 1.2f;
            case RESONANCE_REACTION_FRACTURE:      return 1.5f;
            case RESONANCE_REACTION_ECLIPSE:       return 1.0f + ECLIPSE_STEP * chain;
            case RESONANCE_REACTION_PRISMATIC:
                return 1.0f + PRISMATIC_STEP * std::min(consumedElements, PRISMATIC_CAP);
            default:                               return 1.0f;
        }
    }

    // Activates a status, keeping the later expiry; returns its bit if it was not active before.
    uint32 Activate(uint32& activeUntilMs, uint32 untilMs, uint32 bit, uint32 nowMs)
    {
        uint32 const newly = activeUntilMs > nowMs ? 0 : bit;
        activeUntilMs = std::max(activeUntilMs, untilMs);
        return newly;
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

char const* ResonanceSignalKindName(ResonanceSignalKind kind)
{
    static char const* const names[RESONANCE_SIGNAL_KIND_COUNT] =
    {
        "Physical", "Fire", "Frost", "Nature", "Shadow", "Arcane", "Holy", "Heal", "Absorb"
    };
    return kind < RESONANCE_SIGNAL_KIND_COUNT ? names[kind] : "Unknown";
}

char const* ResonanceReactionName(ResonanceReaction reaction)
{
    static char const* const names[RESONANCE_REACTION_COUNT] =
    {
        "Shatter", "Crush", "Ambush", "Combust", "Cauterize", "Flare", "Thermal Shock", "Flash Freeze",
        "Superconduct", "Conduct", "Overgrowth", "Skybolt", "Nightmare", "Hemorrhage", "Eclipse", "Overload",
        "Prismatic", "Purge", "Smite", "Encore", "Bulwark", "Exorcised", "Penance", "Nova", "Fracture", "Ruin",
        "Second Wind", "Bastion"
    };
    return reaction < RESONANCE_REACTION_COUNT ? names[reaction] : "Unknown";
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

bool IsResonanceSignalSpell(SpellInfo const* spellInfo)
{
    return GetResonanceSpellProfile(spellInfo).signalKindMask != 0;
}

uint32 GetResonanceSpellStatuses(SpellInfo const* spellInfo)
{
    ResonanceSpellProfile const& profile = GetResonanceSpellProfile(spellInfo);
    return profile.elementMask | profile.auraControlMask | profile.castControlMask;
}

uint32 GetResonanceSpellTeamStatuses(SpellInfo const* spellInfo)
{
    ResonanceSpellProfile const& profile = GetResonanceSpellProfile(spellInfo);
    uint32 mask = profile.auraTeamMask | profile.castTeamMask;
    if (profile.signalKindMask & ResonanceBit(RESONANCE_SIGNAL_HEAL))
        mask |= ResonanceBit(RESONANCE_TEAM_RECOVERY);

    return mask;
}

ResonanceRouteSummary GetResonanceRouteSummary(uint32 signalKindMask)
{
    ResonanceRouteSummary summary;
    for (ResonanceRoute const& route : ROUTES)
    {
        if (!(signalKindMask & ResonanceBit(route.kind)))
            continue;

        switch (route.triggerType)
        {
            case ResonanceTrigger::Status:     summary.triggers |= ResonanceBit(route.trigger); break;
            case ResonanceTrigger::TeamStatus: summary.teamTriggers |= ResonanceBit(route.trigger); break;
            case ResonanceTrigger::AnyElement: summary.anyElement = true; break;
            case ResonanceTrigger::Chain:      summary.chain = true; break;
        }

        if (route.output < RESONANCE_STATUS_COUNT)
            summary.leaves |= ResonanceBit(route.output);

        if (route.teamOutput < RESONANCE_TEAM_STATUS_COUNT)
            summary.teamLeaves |= ResonanceBit(route.teamOutput);
    }

    return summary;
}

uint32 GetResonanceTriggerStatuses(uint32 signalKindMask)
{
    uint32 mask = 0;
    for (ResonanceRoute const& route : ROUTES)
        if ((signalKindMask & ResonanceBit(route.kind)) && route.triggerType == ResonanceTrigger::Status)
            mask |= ResonanceBit(route.trigger);

    return mask;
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

    windowMs = sConfigMgr->GetOption<uint32>("CreatureCapture.Resonance.WindowMs", 10000);
    if (windowMs < 1000 || windowMs > 30000)
    {
        LOG_ERROR("module", "CreatureCapture.Resonance.WindowMs = {} is out of range (1000-30000), using default 10000",
            windowMs);
        windowMs = 10000;
    }

    signalMultiplier = sConfigMgr->GetOption<float>("CreatureCapture.Resonance.SignalMultiplier", 2.5f);
    if (signalMultiplier < 1.0f || signalMultiplier > 10.0f)
    {
        LOG_ERROR("module", "CreatureCapture.Resonance.SignalMultiplier = {} is out of range (1-10), using default 2.5",
            signalMultiplier);
        signalMultiplier = 2.5f;
    }

    chainStepPct = sConfigMgr->GetOption<uint32>("CreatureCapture.Resonance.ChainStepPct", 15);
    if (chainStepPct > 100)
    {
        LOG_ERROR("module", "CreatureCapture.Resonance.ChainStepPct = {} is out of range (0-100), using default 15",
            chainStepPct);
        chainStepPct = 15;
    }

    chainCap = sConfigMgr->GetOption<uint32>("CreatureCapture.Resonance.ChainCap", 5);
    if (chainCap > 20)
    {
        LOG_ERROR("module", "CreatureCapture.Resonance.ChainCap = {} is out of range (0-20), using default 5",
            chainCap);
        chainCap = 5;
    }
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

uint32 ResonanceTargetState::GetActiveMask(uint32 nowMs) const
{
    uint32 mask = 0;
    for (uint8 i = 0; i < RESONANCE_STATUS_COUNT; ++i)
        if (activeUntilMs[i] > nowMs)
            mask |= ResonanceBit(i);

    return mask;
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

uint32 ResonanceTeamData::RecordHostileSpell(Unit* target, SpellInfo const* spellInfo, ResonanceHit hit,
    uint32 nowMs)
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
        return 0;

    ResonanceConfig const& config = GetResonanceConfig();
    ResonanceTargetState& state = TouchTarget(target, nowMs);

    float amount = BuildAmount(hit);
    if (profile.affectsArea)
        amount = amount * config.aoeBuildPct / 100.0f;

    if (IsBossTarget(target))
        amount = amount * config.bossBuildPct / 100.0f;

    float const multiSchoolAmount = amount * config.multiSchoolPct / 100.0f;
    uint32 activated = 0;
    for (uint8 i = 0; i < RESONANCE_STATUS_COUNT; ++i)
    {
        uint32 const bit = ResonanceBit(i);
        if (elementMask & bit)
        {
            float const add = (profile.multiSchoolMask & bit) ? multiSchoolAmount : amount;
            if (AddBuildup(state.buildup[i], state.lastBuildMs[i], add, nowMs))
                activated |= Activate(state.activeUntilMs[i], nowMs + ELEMENT_DURATION_MS, bit, nowMs);
        }

        if (!(controlMask & bit))
            continue;

        uint32 duration = StatusDuration(ResonanceStatus(i));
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

        activated |= Activate(state.activeUntilMs[i], nowMs + duration, bit, nowMs);
    }

    return activated;
}

uint32 ResonanceTeamData::RecordHostileMelee(Unit* target, uint32 nowMs)
{
    ResonanceTargetState& state = TouchTarget(target, nowMs);

    float amount = BUILD_MELEE_SWING;
    if (IsBossTarget(target))
        amount = amount * GetResonanceConfig().bossBuildPct / 100.0f;

    if (!AddBuildup(state.buildup[RESONANCE_BREAK], state.lastBuildMs[RESONANCE_BREAK], amount, nowMs))
        return 0;

    return Activate(state.activeUntilMs[RESONANCE_BREAK], nowMs + ELEMENT_DURATION_MS,
        ResonanceBit(RESONANCE_BREAK), nowMs);
}

uint32 ResonanceTeamData::RecordTeamSpell(SpellInfo const* spellInfo, ResonanceHit hit, uint32 nowMs)
{
    ResonanceSpellProfile const& profile = GetResonanceSpellProfile(spellInfo);
    uint32 const mask = hit == ResonanceHit::Cast ? profile.castTeamMask
                      : hit == ResonanceHit::AuraApplied ? profile.auraTeamMask : 0;

    uint32 activated = 0;
    for (uint8 i = 0; i < RESONANCE_TEAM_STATUS_COUNT; ++i)
        if (mask & ResonanceBit(i))
            activated |= Activate(TeamActiveUntilMs[i], nowMs + TEAM_DURATION_MS, ResonanceBit(i), nowMs);

    return activated;
}

uint32 ResonanceTeamData::RecordTeamHeal(ResonanceHit hit, uint32 healed, uint32 nowMs)
{
    if (nowMs - TeamHealPoolMs > HEAL_POOL_WINDOW_MS)
        TeamHealPool = 0;

    TeamHealPool = uint32(std::min<uint64>(uint64(TeamHealPool) + healed, UINT32_MAX));
    TeamHealPoolMs = nowMs;

    float const amount = hit == ResonanceHit::Periodic ? BUILD_PERIODIC : BUILD_DIRECT;
    if (!AddBuildup(TeamBuildup[RESONANCE_TEAM_RECOVERY], TeamLastBuildMs[RESONANCE_TEAM_RECOVERY], amount, nowMs))
        return 0;

    return Activate(TeamActiveUntilMs[RESONANCE_TEAM_RECOVERY], nowMs + TEAM_DURATION_MS,
        ResonanceBit(RESONANCE_TEAM_RECOVERY), nowMs);
}

ResonanceRoute const* ResonanceTeamData::FindRoute(uint32 signalKindMask, ObjectGuid targetGuid, uint32 nowMs) const
{
    ResonanceTargetState const* state = GetTarget(targetGuid);
    for (ResonanceRoute const& route : ROUTES)
    {
        if (!(signalKindMask & ResonanceBit(route.kind)))
            continue;

        switch (route.triggerType)
        {
            case ResonanceTrigger::Status:
                if (state && state->IsActive(ResonanceStatus(route.trigger), nowMs))
                    return &route;

                break;
            case ResonanceTrigger::TeamStatus:
                if (IsTeamActive(ResonanceTeamStatus(route.trigger), nowMs))
                    return &route;

                break;
            case ResonanceTrigger::AnyElement:
                for (uint8 i = 0; state && i < RESONANCE_STATUS_COUNT; ++i)
                    if (IsPrismaticStatus(ResonanceStatus(i)) && state->IsActive(ResonanceStatus(i), nowMs))
                        return &route;

                break;
            case ResonanceTrigger::Chain:
                if (IsChainLive(nowMs) && ChainCount >= route.trigger)
                    return &route;

                break;
        }
    }

    return nullptr;
}

float ResonanceTeamData::FireSignal(ResonanceRoute const& route, Unit* target, ObjectGuid casterGuid, uint32 spellId,
    uint32 nowMs)
{
    ResonanceConfig const& config = GetResonanceConfig();
    ResonanceTargetState& state = TouchTarget(target, nowMs);

    if (!IsChainLive(nowMs))
        ChainCount = 0;

    // Strength is read before the trigger is consumed and the outputs land
    float multiplier = config.signalMultiplier
        * (1.0f + config.chainStepPct / 100.0f * std::min<uint32>(ChainCount, config.chainCap));
    if (state.IsActive(RESONANCE_EXPOSED, nowMs))
        multiplier *= 1.0f + AMPLIFIER_BONUS;

    if (IsTeamActive(RESONANCE_TEAM_FERVOR, nowMs))
        multiplier *= 1.0f + AMPLIFIER_BONUS;

    if (IsBossTarget(target) && !state.IsActive(RESONANCE_BREAK, nowMs))
        multiplier *= BOSS_GATE;

    uint8 consumedElements = 0;
    switch (route.triggerType)
    {
        case ResonanceTrigger::Status:
            // A boss keeps its Break, which is what lifts the boss penalty for the rest of the chain
            if (route.trigger != RESONANCE_BREAK || !IsBossTarget(target))
                state.activeUntilMs[route.trigger] = 0;

            break;
        case ResonanceTrigger::TeamStatus:
            TeamActiveUntilMs[route.trigger] = 0;
            break;
        case ResonanceTrigger::AnyElement:
            for (uint8 i = 0; i < RESONANCE_STATUS_COUNT; ++i)
            {
                if (!IsPrismaticStatus(ResonanceStatus(i)) || !state.IsActive(ResonanceStatus(i), nowMs))
                    continue;

                state.activeUntilMs[i] = 0;
                ++consumedElements;
            }
            break;
        case ResonanceTrigger::Chain:
            break;
    }

    uint8 const chain = ChainCount < UINT8_MAX ? ChainCount + 1 : UINT8_MAX;
    multiplier *= ReactionFactor(route.reaction, chain, consumedElements);

    uint32 storedAmount = 0;
    if (route.reaction == RESONANCE_REACTION_SMITE)
    {
        storedAmount = nowMs - TeamHealPoolMs > HEAL_POOL_WINDOW_MS ? 0 : TeamHealPool;
        TeamHealPool = 0;
    }

    switch (route.reaction)
    {
        case RESONANCE_REACTION_SUPERCONDUCT:
            state.superconductUntilMs = nowMs + SUPERCONDUCT_DURATION_MS;
            break;
        case RESONANCE_REACTION_PENANCE:
            state.penanceUntilMs = nowMs + PENANCE_DURATION_MS;
            break;
        case RESONANCE_REACTION_SECOND_WIND:
            state.secondWindUntilMs = nowMs + SECOND_WIND_DURATION_MS;
            state.secondWindSpellId = spellId;
            break;
        case RESONANCE_REACTION_BASTION:
            state.bastionUntilMs = nowMs + BASTION_DURATION_MS;
            break;
        default:
            break;
    }

    if (route.output < RESONANCE_STATUS_COUNT)
    {
        state.buildup[route.output] = 0.0f;
        state.activeUntilMs[route.output] = nowMs + StatusDuration(route.output);
    }

    if (route.teamOutput < RESONANCE_TEAM_STATUS_COUNT)
        TeamActiveUntilMs[route.teamOutput] = nowMs + TEAM_DURATION_MS;

    ChainCount = chain;
    ChainUntilMs = nowMs + config.windowMs;
    LastSignalCaster = casterGuid;

    // A guardian's newer Signal replaces its older one; other guardians' Signals keep landing
    std::erase_if(Pending, [casterGuid, nowMs](ResonancePendingSignal const& pending)
    {
        return pending.casterGuid == casterGuid || pending.untilMs <= nowMs;
    });

    ResonancePendingSignal& pending = Pending.emplace_back();
    pending.casterGuid = casterGuid;
    pending.targetGuid = target->GetGUID();
    pending.spellId = spellId;
    pending.multiplier = multiplier;
    pending.untilMs = nowMs + RESONANCE_SIGNAL_HIT_WINDOW_MS;
    pending.reaction = route.reaction;
    pending.chain = chain;
    pending.storedAmount = storedAmount;
    LastReadyCaster.Clear();
    return multiplier;
}

float ResonanceTeamData::GetSignalMultiplier(ObjectGuid casterGuid, uint32 spellId, uint32 nowMs) const
{
    for (ResonancePendingSignal const& pending : Pending)
        if (pending.Matches(casterGuid, spellId, nowMs))
            return pending.multiplier;

    return 1.0f;
}

ResonancePendingSignal* ResonanceTeamData::FindPending(ObjectGuid casterGuid, uint32 spellId, uint32 nowMs)
{
    for (ResonancePendingSignal& pending : Pending)
        if (pending.Matches(casterGuid, spellId, nowMs))
            return &pending;

    return nullptr;
}

bool ResonanceTeamData::IsSuperconducted(ObjectGuid targetGuid, uint32 nowMs) const
{
    ResonanceTargetState const* state = GetTarget(targetGuid);
    return state && state->superconductUntilMs > nowMs;
}
