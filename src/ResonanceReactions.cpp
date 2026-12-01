/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 *
 * What each resonance reaction does beyond the Signal multiplier (PLAN section 4). Strength-only reactions
 * (Shatter, Ambush, Flare, Thermal Shock, Nightmare's hit, Eclipse, Prismatic, Purge's hit, Fracture) are folded into
 * the multiplier by the engine. Windows that change later hits (Superconduct, Penance, Second Wind, Bastion) are
 * applied in ResonanceGuardian.cpp's hooks, which use the splash and leech helpers at the bottom of this file.
 */

#include "CellImpl.h"
#include "CreatureCapture.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "Resonance.h"
#include "ResonanceGuardian.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Unit.h"

#include <algorithm>
#include <list>
#include <vector>

namespace
{
    // Frostbite: a plain 5s root aura, used by Flash Freeze.
    constexpr uint32 SPELL_FLASH_FREEZE_ROOT = 12494;
    constexpr int32  FLASH_FREEZE_DURATION_MS = 3000;

    constexpr float  BURST_RANGE = 8.0f;          // Combust and Overload splash radius around the target
    constexpr float  COMBUST_SPLASH = 0.4f;
    constexpr float  COMBUST_POISONED_SPLASH = 1.0f; // enemies with an active Poison take the full hit
    constexpr float  OVERLOAD_SPLASH = 0.4f;
    constexpr float  CONDUCT_RANGE = 10.0f;
    constexpr float  CONDUCT_ARC = 0.5f;
    constexpr uint8  CONDUCT_JUMPS = 2;
    constexpr float  SKYBOLT_STRIKE = 0.5f;
    constexpr float  OVERGROWTH_TICK = 0.15f;
    constexpr uint8  OVERGROWTH_TICKS = 5;
    constexpr int32  NIGHTMARE_FEAR_EXTEND_MS = 3000;
    constexpr float  HEMORRHAGE_LEECH = 0.3f;
    constexpr float  PURGE_TEAM_HEAL = 0.1f;
    constexpr float  SMITE_CONVERSION = 0.5f;
    constexpr float  ENCORE_TEAM_HEAL = 0.5f;
    constexpr float  BULWARK_BURST = 0.5f;
    constexpr float  CRUSH_MAX_ARMOR_COMPENSATION = 3.0f;
    constexpr float  EXORCISED_TICK = 0.2f;          // three ticks, 2s apart: 60% of the hit over 6s
    constexpr uint8  EXORCISED_TICKS = 3;
    constexpr uint32 EXORCISED_TICK_MS = 2000;
    constexpr float  NOVA_SPLASH = 0.5f;
    // Veil of Shadow: a plain curse whose only effect is -50% healing taken, used by Ruin.
    constexpr uint32 SPELL_RUIN_HEALING_CUT = 53803;
    constexpr int32  RUIN_DURATION_MS = 8000;

    thread_local bool s_resolvingReaction = false;

    struct ReactionGuard
    {
        ReactionGuard() { s_resolvingReaction = true; }
        ~ReactionGuard() { s_resolvingReaction = false; }
    };

    void DealReactionDamage(Unit* caster, Unit* victim, SpellInfo const* spellInfo, uint32 amount,
        SpellSchoolMask schoolMask)
    {
        if (!amount || !victim || !victim->IsAlive() || !caster->IsValidAttackTarget(victim))
            return;

        ReactionGuard guard;
        SpellNonMeleeDamage damageInfo(caster, victim, spellInfo, schoolMask);
        caster->CalculateSpellDamageTaken(&damageInfo, int32(amount), spellInfo);
        caster->SendSpellNonMeleeDamageLog(&damageInfo);
        caster->DealSpellDamage(&damageInfo, false);
    }

    void DealReactionHeal(Unit* caster, Unit* target, SpellInfo const* spellInfo, uint32 amount)
    {
        if (!amount || !target || !target->IsAlive())
            return;

        ReactionGuard guard;
        HealInfo healInfo(caster, target, amount, spellInfo, spellInfo->GetSchoolMask());
        caster->HealBySpell(healInfo);
    }

    // The owner and their summoned guardians.
    std::vector<Unit*> TeamMembers(Player* owner)
    {
        std::vector<Unit*> members = { owner };
        for (ObjectGuid const& guid : GetSummonedCapturedGuardians(owner))
            if (Unit* guardian = ObjectAccessor::GetUnit(*owner, guid))
                members.push_back(guardian);

        return members;
    }

    // Resonance enemies around the target, the target itself excluded, nearest first.
    std::vector<Unit*> EnemiesAround(Player* owner, Unit* caster, Unit* target, float range)
    {
        std::list<Unit*> found;
        Acore::AnyUnfriendlyUnitInObjectRangeCheck check(target, owner, range);
        Acore::UnitListSearcher<Acore::AnyUnfriendlyUnitInObjectRangeCheck> searcher(target, found, check);
        Cell::VisitObjects(target, searcher, range);

        std::vector<Unit*> enemies;
        for (Unit* unit : found)
            if (unit != target && IsResonanceEnemy(owner, unit) && caster->IsValidAttackTarget(unit))
                enemies.push_back(unit);

        std::sort(enemies.begin(), enemies.end(), [target](Unit const* a, Unit const* b)
        {
            return target->GetExactDist(a) < target->GetExactDist(b);
        });
        return enemies;
    }

    // Combust: every enemy near the target is hit; those with an active Poison take the full hit.
    void Combust(Player* owner, Unit* caster, Unit* target, SpellInfo const* spellInfo, uint32 amount)
    {
        ResonanceTeamData const* data = GetResonanceTeamData(owner);
        uint32 const nowMs = ResonanceNowMs();
        for (Unit* enemy : EnemiesAround(owner, caster, target, BURST_RANGE))
        {
            ResonanceTargetState const* state = data->GetTarget(enemy->GetGUID());
            bool const poisoned = state && state->IsActive(RESONANCE_POISON, nowMs);
            DealReactionDamage(caster, enemy, spellInfo,
                uint32(amount * (poisoned ? COMBUST_POISONED_SPLASH : COMBUST_SPLASH)), SPELL_SCHOOL_MASK_FIRE);
        }
    }

    bool IsBleedAura(SpellInfo const* spellInfo, uint8 effIndex)
    {
        return spellInfo->Mechanic == MECHANIC_BLEED || spellInfo->Effects[effIndex].Mechanic == MECHANIC_BLEED
            || (spellInfo->GetSchoolMask() & SPELL_SCHOOL_MASK_NORMAL);
    }

    // Cauterize: the team's bleeds on the target end, and the damage they had left lands at once as fire.
    void Cauterize(Player* owner, Unit* caster, Unit* target, SpellInfo const* spellInfo)
    {
        uint64 remaining = 0;
        std::vector<Aura*> bleeds;
        for (AuraEffect const* effect : target->GetAuraEffectsByType(SPELL_AURA_PERIODIC_DAMAGE))
        {
            Aura* aura = effect->GetBase();
            if (!IsBleedAura(aura->GetSpellInfo(), effect->GetEffIndex())
                || !IsResonanceTeamMember(owner, aura->GetCaster()))
                continue;

            int32 const ticksLeft = effect->GetTotalTicks() - int32(effect->GetTickNumber());
            if (ticksLeft > 0 && effect->GetAmount() > 0)
                remaining += uint64(effect->GetAmount()) * ticksLeft;

            if (std::find(bleeds.begin(), bleeds.end(), aura) == bleeds.end())
                bleeds.push_back(aura);
        }

        // Removed outside the loop: removal changes the aura effect list being walked
        for (Aura* aura : bleeds)
            aura->Remove();

        DealReactionDamage(caster, target, spellInfo, uint32(std::min<uint64>(remaining, UINT32_MAX)),
            SPELL_SCHOOL_MASK_FIRE);
    }

    void FlashFreeze(Unit* caster, Unit* target)
    {
        if (Aura* root = caster->AddAura(SPELL_FLASH_FREEZE_ROOT, target))
        {
            root->SetMaxDuration(FLASH_FREEZE_DURATION_MS);
            root->SetDuration(FLASH_FREEZE_DURATION_MS);
        }
    }

    // Conduct: the hit arcs to the nearest enemies around the target.
    void Conduct(Player* owner, Unit* caster, Unit* target, SpellInfo const* spellInfo, uint32 amount)
    {
        std::vector<Unit*> const enemies = EnemiesAround(owner, caster, target, CONDUCT_RANGE);
        for (size_t i = 0; i < enemies.size() && i < CONDUCT_JUMPS; ++i)
            DealReactionDamage(caster, enemies[i], spellInfo, uint32(amount * CONDUCT_ARC), SPELL_SCHOOL_MASK_NATURE);
    }

    // Overgrowth: while the target stays rooted, thorns hit it every second.
    void Overgrowth(Unit* caster, ObjectGuid targetGuid, SpellInfo const* spellInfo, uint32 amount)
    {
        uint32 const tick = uint32(amount * OVERGROWTH_TICK);
        uint32 const spellId = spellInfo->Id;
        for (uint8 i = 1; i <= OVERGROWTH_TICKS; ++i)
        {
            caster->m_Events.AddEventAtOffset([caster, targetGuid, spellId, tick]()
            {
                Unit* target = ObjectAccessor::GetUnit(*caster, targetGuid);
                SpellInfo const* thornInfo = sSpellMgr->GetSpellInfo(spellId);
                if (target && thornInfo && target->HasAuraType(SPELL_AURA_MOD_ROOT))
                    DealReactionDamage(caster, target, thornInfo, tick, SPELL_SCHOOL_MASK_NATURE);
            }, Milliseconds(i * 1000));
        }
    }

    // Nightmare: the team's fears on the target last longer.
    void Nightmare(Player* owner, Unit* target)
    {
        std::vector<Aura*> fears;
        for (AuraEffect const* effect : target->GetAuraEffectsByType(SPELL_AURA_MOD_FEAR))
        {
            Aura* aura = effect->GetBase();
            if (IsResonanceTeamMember(owner, aura->GetCaster())
                && std::find(fears.begin(), fears.end(), aura) == fears.end())
                fears.push_back(aura);
        }

        for (Aura* aura : fears)
        {
            int32 const duration = aura->GetDuration() + NIGHTMARE_FEAR_EXTEND_MS;
            aura->SetMaxDuration(std::max(aura->GetMaxDuration(), duration));
            aura->SetDuration(duration);
        }
    }

    // Overload: an arcane burst hits every enemy near the target.
    void Overload(Player* owner, Unit* caster, Unit* target, SpellInfo const* spellInfo, uint32 amount)
    {
        for (Unit* enemy : EnemiesAround(owner, caster, target, BURST_RANGE))
            DealReactionDamage(caster, enemy, spellInfo, uint32(amount * OVERLOAD_SPLASH), SPELL_SCHOOL_MASK_ARCANE);
    }

    // Exorcised: holy damage over time, and one Magic buff is dispelled from the target.
    void Exorcised(Unit* caster, Unit* target, SpellInfo const* spellInfo, uint32 amount)
    {
        uint32 buffId = 0;
        ObjectGuid buffCaster;
        for (auto const& [auraId, aurApp] : target->GetAppliedAuras())
        {
            Aura const* aura = aurApp->GetBase();
            if (aurApp->IsPositive() && !aura->IsPassive() && aura->GetSpellInfo()->Dispel == DISPEL_MAGIC)
            {
                buffId = auraId;
                buffCaster = aura->GetCasterGUID();
                break;
            }
        }

        // Removed outside the loop: removal changes the aura map being walked
        if (buffId)
            target->RemoveAurasDueToSpellByDispel(buffId, spellInfo->Id, buffCaster, caster);

        uint32 const tick = uint32(amount * EXORCISED_TICK);
        uint32 const spellId = spellInfo->Id;
        ObjectGuid const targetGuid = target->GetGUID();
        for (uint8 i = 1; i <= EXORCISED_TICKS; ++i)
        {
            caster->m_Events.AddEventAtOffset([caster, targetGuid, spellId, tick]()
            {
                Unit* victim = ObjectAccessor::GetUnit(*caster, targetGuid);
                if (SpellInfo const* tickInfo = sSpellMgr->GetSpellInfo(spellId))
                    DealReactionDamage(caster, victim, tickInfo, tick, SPELL_SCHOOL_MASK_HOLY);
            }, Milliseconds(i * EXORCISED_TICK_MS));
        }
    }

    // Nova: a holy blast hits every enemy near the target.
    void Nova(Player* owner, Unit* caster, Unit* target, SpellInfo const* spellInfo, uint32 amount)
    {
        for (Unit* enemy : EnemiesAround(owner, caster, target, BURST_RANGE))
            DealReactionDamage(caster, enemy, spellInfo, uint32(amount * NOVA_SPLASH), SPELL_SCHOOL_MASK_HOLY);
    }

    // Ruin: the target receives less healing.
    void Ruin(Unit* caster, Unit* target)
    {
        if (Aura* curse = caster->AddAura(SPELL_RUIN_HEALING_CUT, target))
        {
            curse->SetMaxDuration(RUIN_DURATION_MS);
            curse->SetDuration(RUIN_DURATION_MS);
        }
    }

    void HealTeam(Player* owner, Unit* caster, SpellInfo const* spellInfo, uint32 amount)
    {
        for (Unit* member : TeamMembers(owner))
            DealReactionHeal(caster, member, spellInfo, amount);
    }

    void RunReaction(Unit* caster, ObjectGuid ownerGuid, ResonancePendingSignal const& pending, uint32 amount)
    {
        Player* owner = ObjectAccessor::GetPlayer(*caster, ownerGuid);
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(pending.spellId);
        if (!owner || !spellInfo)
            return;

        Unit* target = ObjectAccessor::GetUnit(*caster, pending.targetGuid);
        bool const hasTarget = target && target->IsAlive();
        switch (pending.reaction)
        {
            case RESONANCE_REACTION_COMBUST:
                if (hasTarget)
                    Combust(owner, caster, target, spellInfo, amount);

                break;
            case RESONANCE_REACTION_CAUTERIZE:
                if (hasTarget)
                    Cauterize(owner, caster, target, spellInfo);

                break;
            case RESONANCE_REACTION_FLASH_FREEZE:
                if (hasTarget)
                    FlashFreeze(caster, target);

                break;
            case RESONANCE_REACTION_CONDUCT:
                if (hasTarget)
                    Conduct(owner, caster, target, spellInfo, amount);

                break;
            case RESONANCE_REACTION_OVERGROWTH:
                Overgrowth(caster, pending.targetGuid, spellInfo, amount);
                break;
            case RESONANCE_REACTION_SKYBOLT:
                DealReactionDamage(caster, target, spellInfo, uint32(amount * SKYBOLT_STRIKE),
                    SPELL_SCHOOL_MASK_NATURE);
                break;
            case RESONANCE_REACTION_NIGHTMARE:
                if (hasTarget)
                    Nightmare(owner, target);

                break;
            case RESONANCE_REACTION_HEMORRHAGE:
                DealReactionHeal(caster, owner, spellInfo, uint32(amount * HEMORRHAGE_LEECH));
                break;
            case RESONANCE_REACTION_OVERLOAD:
                if (hasTarget)
                    Overload(owner, caster, target, spellInfo, amount);

                break;
            case RESONANCE_REACTION_PURGE:
                HealTeam(owner, caster, spellInfo, uint32(amount * PURGE_TEAM_HEAL));
                break;
            case RESONANCE_REACTION_SMITE:
                DealReactionDamage(caster, target, spellInfo, uint32(pending.storedAmount * SMITE_CONVERSION),
                    SPELL_SCHOOL_MASK_HOLY);
                break;
            case RESONANCE_REACTION_ENCORE:
                HealTeam(owner, caster, spellInfo, uint32(amount * ENCORE_TEAM_HEAL));
                break;
            case RESONANCE_REACTION_BULWARK:
                DealReactionDamage(caster, target, spellInfo, uint32(amount * BULWARK_BURST),
                    spellInfo->GetSchoolMask());
                break;
            case RESONANCE_REACTION_EXORCISED:
                if (hasTarget)
                    Exorcised(caster, target, spellInfo, amount);

                break;
            case RESONANCE_REACTION_NOVA:
                if (hasTarget)
                    Nova(owner, caster, target, spellInfo, amount);

                break;
            case RESONANCE_REACTION_RUIN:
                if (hasTarget)
                    Ruin(caster, target);

                break;
            default:
                break;
        }
    }
}

bool IsResolvingResonanceReaction()
{
    return s_resolvingReaction;
}

int32 AdjustResonanceSignalDamage(ResonancePendingSignal const& pending, Unit* attacker, Unit* target, int32 damage,
    SpellInfo const* spellInfo)
{
    if (pending.reaction != RESONANCE_REACTION_CRUSH || damage <= 0
        || !Unit::IsDamageReducedByArmor(spellInfo->GetSchoolMask(), spellInfo))
        return damage;

    // The hook runs before armor; scale up by what armor will take so the hit lands as if unarmored
    uint32 const reduced = Unit::CalcArmorReducedDamage(attacker, target, uint32(damage), spellInfo);
    if (!reduced)
        return damage;

    float const compensation = std::min(float(damage) / reduced, CRUSH_MAX_ARMOR_COMPENSATION);
    return int32(damage * compensation);
}

void QueueResonanceReaction(Player* owner, Unit* caster, ResonancePendingSignal const& pending, uint32 amount)
{
    ObjectGuid const ownerGuid = owner->GetGUID();
    // The event belongs to the caster, so it never runs after the caster is gone
    caster->m_Events.AddEventAtOffset([caster, ownerGuid, pending, amount]()
    {
        RunReaction(caster, ownerGuid, pending, amount);
    }, Milliseconds(0));
}

void QueueResonanceSplash(Player* owner, Unit* caster, Unit* target, SpellInfo const* spellInfo, uint32 amount)
{
    uint32 const splash = uint32(amount * RESONANCE_PENANCE_SPLASH);
    if (!splash)
        return;

    ObjectGuid const ownerGuid = owner->GetGUID();
    ObjectGuid const targetGuid = target->GetGUID();
    uint32 const spellId = spellInfo->Id;
    caster->m_Events.AddEventAtOffset([caster, ownerGuid, targetGuid, spellId, splash]()
    {
        Player* teamOwner = ObjectAccessor::GetPlayer(*caster, ownerGuid);
        Unit* center = ObjectAccessor::GetUnit(*caster, targetGuid);
        SpellInfo const* splashInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!teamOwner || !center || !splashInfo)
            return;

        for (Unit* enemy : EnemiesAround(teamOwner, caster, center, RESONANCE_PENANCE_RANGE))
            DealReactionDamage(caster, enemy, splashInfo, splash, SPELL_SCHOOL_MASK_HOLY);
    }, Milliseconds(0));
}

void QueueResonanceLeech(Unit* hitter, uint32 spellId, uint32 amount)
{
    if (!amount)
        return;

    hitter->m_Events.AddEventAtOffset([hitter, spellId, amount]()
    {
        if (SpellInfo const* healInfo = sSpellMgr->GetSpellInfo(spellId))
            DealReactionHeal(hitter, hitter, healInfo, amount);
    }, Milliseconds(0));
}
