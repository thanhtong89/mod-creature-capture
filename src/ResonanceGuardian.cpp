/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 *
 * Connects the resonance engine to captured guardians: decides which units belong to a player's guardian team,
 * feeds their spell hits, auras, heals and melee swings into that team's ResonanceTeamData, and fires Signals.
 */

#include "AllSpellScript.h"
#include "Chat.h"
#include "Creature.h"
#include "CreatureCapture.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "PlayerScript.h"
#include "Resonance.h"
#include "ResonanceGuardian.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "TemporarySummon.h"
#include "UnitScript.h"
#include "WorldScript.h"

#include <algorithm>
#include <optional>
#include <sstream>

constexpr char RESONANCE_DATA_KEY[] = "CaptureResonance";

Player* GetResonanceGuardianSideOwner(Unit* unit)
{
    if (!unit)
        return nullptr;

    if (Player* owner = GetCapturedGuardianOwner(unit))
        return owner;

    if (TempSummon* summon = unit->ToTempSummon())
        return GetCapturedGuardianOwner(summon->GetSummonerUnit());

    return nullptr;
}

Player* ResolveResonanceTeam(Unit* unit)
{
    if (!unit || !GetResonanceConfig().enabled)
        return nullptr;

    if (Player* owner = GetResonanceGuardianSideOwner(unit))
        return owner;

    if (!GetResonanceConfig().ownerSpellsCount)
        return nullptr;

    // The owner and the owner's own pets and totems
    Player* player = unit->GetCharmerOrOwnerPlayerOrPlayerItself();
    return player && HasActiveCapturedGuardian(player) ? player : nullptr;
}

bool IsResonanceTeamMember(Player* owner, Unit* unit)
{
    return unit && (unit->GetCharmerOrOwnerPlayerOrPlayerItself() == owner
        || GetResonanceGuardianSideOwner(unit) == owner);
}

bool IsResonanceEnemy(Player* owner, Unit* target)
{
    return target && target->IsCreature() && target->IsAlive() && !target->IsControlledByPlayer()
        && !owner->IsFriendlyTo(target);
}

ResonanceTeamData* GetResonanceTeamData(Player* owner)
{
    return owner->CustomData.GetDefault<ResonanceTeamData>(RESONANCE_DATA_KEY);
}

namespace
{
    constexpr char RESONANCE_TAG[] = "|cff66ccff[Resonance]|r";
    constexpr uint32 READY_REPEAT_MS = 10000; // the same guardian and reaction is announced again after this long

    // The enemy a Signal fires at: the owner's selection, else the owner's victim, else a guardian's victim.
    Unit* ResolveSignalTarget(Player* owner, std::vector<CapturedGuardianSignal> const& signals)
    {
        if (Unit* selected = owner->GetSelectedUnit(); IsResonanceEnemy(owner, selected))
            return selected;

        if (Unit* victim = owner->GetVictim(); IsResonanceEnemy(owner, victim))
            return victim;

        for (CapturedGuardianSignal const& signal : signals)
            if (Creature* guardian = ObjectAccessor::GetCreature(*owner, signal.guardianGuid))
                if (Unit* victim = guardian->GetVictim(); IsResonanceEnemy(owner, victim))
                    return victim;

        return nullptr;
    }

    // Triggered casts skip the caster's control and silence checks, so make them here.
    bool CanCastSignal(Creature* guardian, SpellInfo const* spellInfo)
    {
        if (!guardian->IsAlive() || guardian->HasUnitState(UNIT_STATE_LOST_CONTROL))
            return false;

        if ((spellInfo->PreventionType & SPELL_PREVENTION_TYPE_SILENCE) && guardian->HasUnitFlag(UNIT_FLAG_SILENCED))
            return false;

        bool const pacified = guardian->HasUnitFlag(UNIT_FLAG_PACIFIED);
        return !pacified || !(spellInfo->PreventionType & SPELL_PREVENTION_TYPE_PACIFY);
    }

    struct SignalChoice
    {
        uint8 slot = 0;
        Creature* guardian = nullptr;
        SpellInfo const* spellInfo = nullptr;
        ResonanceRoute const* route = nullptr;
    };

    // This guardian's Signal and the route it would take against the target, if it can fire now. Consecutive
    // Signals have to come from different guardians.
    std::optional<SignalChoice> TrySignal(Player* owner, ResonanceTeamData const& data,
        CapturedGuardianSignal const& signal, Unit* target, uint32 nowMs)
    {
        if (data.IsChainLive(nowMs) && signal.guardianGuid == data.LastSignalCaster)
            return std::nullopt;

        Creature* guardian = ObjectAccessor::GetCreature(*owner, signal.guardianGuid);
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(signal.spellId);
        if (!guardian || !spellInfo || !CanCastSignal(guardian, spellInfo))
            return std::nullopt;

        uint32 const kinds = GetResonanceSpellProfile(spellInfo).signalKindMask;
        if (ResonanceRoute const* route = data.FindRoute(kinds, target->GetGUID(), nowMs))
            return SignalChoice{ signal.slot, guardian, spellInfo, route };

        return std::nullopt;
    }

    // First guardian in slot order whose Signal can fire against the target.
    std::optional<SignalChoice> FindSignal(Player* owner, ResonanceTeamData const& data,
        std::vector<CapturedGuardianSignal> const& signals, Unit* target, uint32 nowMs)
    {
        for (CapturedGuardianSignal const& signal : signals)
            if (std::optional<SignalChoice> choice = TrySignal(owner, data, signal, target, nowMs))
                return choice;

        return std::nullopt;
    }

    // Every guardian whose Signal can fire against the target, in slot order.
    std::vector<SignalChoice> ReadySignals(Player* owner, ResonanceTeamData const& data,
        std::vector<CapturedGuardianSignal> const& signals, Unit* target, uint32 nowMs)
    {
        std::vector<SignalChoice> ready;
        for (CapturedGuardianSignal const& signal : signals)
            if (std::optional<SignalChoice> choice = TrySignal(owner, data, signal, target, nowMs))
                ready.push_back(*choice);

        return ready;
    }

    // Tells the owner a Signal can fire, once per guardian and reaction until it changes or READY_REPEAT_MS passes.
    void AnnounceSignalReady(Player* owner, ResonanceTeamData& data, Unit* target, uint32 nowMs)
    {
        std::vector<CapturedGuardianSignal> const signals = GetCapturedGuardianSignals(owner);
        if (signals.empty() || ResolveSignalTarget(owner, signals) != target)
            return;

        std::optional<SignalChoice> choice = FindSignal(owner, data, signals, target, nowMs);
        if (!choice)
            return;

        if (data.LastReadyCaster == choice->guardian->GetGUID() && data.LastReadyReaction == choice->route->reaction
            && nowMs - data.LastReadyMs < READY_REPEAT_MS)
            return;

        data.LastReadyCaster = choice->guardian->GetGUID();
        data.LastReadyReaction = choice->route->reaction;
        data.LastReadyMs = nowMs;
        ChatHandler(owner->GetSession()).PSendSysMessage("{} Signal ready: {} - {}", RESONANCE_TAG,
            choice->guardian->GetName(), ResonanceReactionName(choice->route->reaction));
        SendCapturedGuardianAddonMessage(owner, Acore::StringFormat("SIGREADY:{}:{}", choice->slot,
            ResonanceReactionName(choice->route->reaction)));
    }

    // Moves the guardian into casting range and line of sight of the Signal's target.
    void StepIn(Creature* guardian, Unit* castTarget, SpellInfo const* spellInfo)
    {
        guardian->InterruptNonMeleeSpells(false);

        float const range = spellInfo->GetMaxRange(spellInfo->IsPositive(), guardian);
        bool const inRange = !range || guardian->IsWithinDistInMap(castTarget, range);
        if (guardian == castTarget || (inRange && guardian->IsWithinLOSInMap(castTarget)))
            return;

        // Beside the target, on the side the guardian is coming from
        float x, y, z;
        castTarget->GetClosePoint(x, y, z, guardian->GetCombatReach(), 0.0f,
            castTarget->GetAngle(guardian) - castTarget->GetOrientation());
        guardian->NearTeleportTo(x, y, z, guardian->GetAngle(castTarget));
    }

    // Fires the first ready Signal, or the given guardian's (slot 1-4).
    void FireSignal(Player* owner, ChatHandler* handler, Optional<uint8> guardianSlot)
    {
        uint32 const nowMs = ResonanceNowMs();
        std::vector<CapturedGuardianSignal> const signals = GetCapturedGuardianSignals(owner);
        if (signals.empty())
        {
            handler->PSendSysMessage("{} None of your summoned guardians has a Signal. Target one and use "
                ".capture signal <spell slot 1-8>.", RESONANCE_TAG);
            return;
        }

        Unit* target = ResolveSignalTarget(owner, signals);
        if (!target)
        {
            handler->PSendSysMessage("{} No enemy to Signal against.", RESONANCE_TAG);
            return;
        }

        ResonanceTeamData* data = GetResonanceTeamData(owner);
        std::optional<SignalChoice> choice;
        if (guardianSlot)
        {
            auto const signal = std::find_if(signals.begin(), signals.end(),
                [&](CapturedGuardianSignal const& s) { return s.slot + 1 == *guardianSlot; });
            if (signal == signals.end())
            {
                handler->PSendSysMessage("{} Guardian {} is not summoned or has no Signal.", RESONANCE_TAG,
                    *guardianSlot);
                return;
            }

            choice = TrySignal(owner, *data, *signal, target, nowMs);
            if (!choice)
            {
                Creature* guardian = ObjectAccessor::GetCreature(*owner, signal->guardianGuid);
                std::string const name = guardian ? guardian->GetName() : "That guardian";
                if (data->IsChainLive(nowMs) && signal->guardianGuid == data->LastSignalCaster)
                    handler->PSendSysMessage("{} {} fired the last link; another guardian has to continue the chain.",
                        RESONANCE_TAG, name);
                else
                    handler->PSendSysMessage("{} {}'s Signal has nothing to react with on {}.", RESONANCE_TAG, name,
                        target->GetName());

                return;
            }
        }
        else
        {
            choice = FindSignal(owner, *data, signals, target, nowMs);
            if (!choice)
            {
                handler->PSendSysMessage("{} No Signal is ready against {}.", RESONANCE_TAG, target->GetName());
                return;
            }
        }

        Creature* guardian = choice->guardian;
        SpellInfo const* spellInfo = choice->spellInfo;
        Unit* castTarget = spellInfo->IsPositive() ? static_cast<Unit*>(owner) : target;

        StepIn(guardian, castTarget, spellInfo);

        // Fired before the cast so the multiplier is pending when an instant spell's hits land inside CastSpell
        uint8 const chain = data->IsChainLive(nowMs) ? data->ChainCount + 1 : 1;
        float const multiplier = data->FireSignal(*choice->route, target, guardian->GetGUID(), spellInfo->Id, nowMs);
        guardian->CastSpell(castTarget, spellInfo->Id, TRIGGERED_FULL_MASK);
        StartCapturedGuardianCooldown(guardian, spellInfo->Id, RESONANCE_SIGNAL_HIT_WINDOW_MS);

        handler->PSendSysMessage("{} {}: {}! x{:.2f} (chain {})", RESONANCE_TAG, guardian->GetName(),
            ResonanceReactionName(choice->route->reaction), multiplier, chain);
        SendCapturedGuardianAddonMessage(owner, Acore::StringFormat("SIGNAL:{}:{}:{:.2f}:{}", choice->slot,
            ResonanceReactionName(choice->route->reaction), multiplier, chain));

        AnnounceSignalReady(owner, *data, target, nowMs);
    }

    // guardianSlot (1-4) names the guardian; without it the selected summoned guardian is used.
    void DesignateSignal(Player* owner, ChatHandler* handler, uint8 spellSlot, Optional<uint8> guardianSlot)
    {
        int8 slot = -1;
        if (guardianSlot)
        {
            if (*guardianSlot < 1 || !IsCapturedGuardianSlotOccupied(owner, *guardianSlot - 1))
            {
                handler->PSendSysMessage("{} Guardian slot {} is empty.", RESONANCE_TAG, *guardianSlot);
                return;
            }

            slot = *guardianSlot - 1;
        }
        else
            slot = GetSelectedCapturedGuardianSlot(owner);

        if (slot < 0)
        {
            handler->PSendSysMessage("{} Target one of your summoned guardians first.", RESONANCE_TAG);
            return;
        }

        if (!spellSlot)
        {
            SetCapturedGuardianSignalSlot(owner, slot, GUARDIAN_NO_SIGNAL_SLOT);
            handler->PSendSysMessage("{} Signal cleared.", RESONANCE_TAG);
            return;
        }

        if (spellSlot > 8)
        {
            handler->PSendSysMessage("{} Spell slot must be 1-8 (0 clears the Signal).", RESONANCE_TAG);
            return;
        }

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(GetCapturedGuardianSpell(owner, slot, spellSlot - 1));
        if (!spellInfo)
        {
            handler->PSendSysMessage("{} Spell slot {} is empty.", RESONANCE_TAG, spellSlot);
            return;
        }

        uint32 const kinds = GetResonanceSpellProfile(spellInfo).signalKindMask;
        if (!kinds)
        {
            handler->PSendSysMessage("{} {} cannot be a Signal: it has to deal damage, heal or absorb.",
                RESONANCE_TAG, spellInfo->SpellName[0]);
            return;
        }

        std::string kindNames;
        for (uint8 i = 0; i < RESONANCE_SIGNAL_KIND_COUNT; ++i)
        {
            if (!(kinds & ResonanceBit(i)))
                continue;

            if (!kindNames.empty())
                kindNames += ", ";

            kindNames += ResonanceSignalKindName(ResonanceSignalKind(i));
        }

        SetCapturedGuardianSignalSlot(owner, slot, spellSlot - 1);
        handler->PSendSysMessage("{} Signal set to {} ({}).", RESONANCE_TAG, spellInfo->SpellName[0], kindNames);
    }

    void RecordHostile(Unit* attacker, Unit* target, SpellInfo const* spellInfo, ResonanceHit hit)
    {
        if (!spellInfo)
            return;

        Player* owner = ResolveResonanceTeam(attacker);
        if (!owner || !IsResonanceEnemy(owner, target))
            return;

        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetResonanceTeamData(owner);
        if (data->RecordHostileSpell(target, spellInfo, hit, nowMs))
            AnnounceSignalReady(owner, *data, target, nowMs);
    }

    // Team statuses can open Signal routes too; check against whatever the Signal would target.
    void AnnounceAfterTeamStatus(Player* owner, ResonanceTeamData& data, uint32 nowMs)
    {
        if (Unit* target = ResolveSignalTarget(owner, GetCapturedGuardianSignals(owner)))
            AnnounceSignalReady(owner, data, target, nowMs);
    }

    // The pending Signal of the caster's team if this hit is one of its hits, else nullptr.
    ResonancePendingSignal* FindPendingSignal(Unit* caster, SpellInfo const* spellInfo, Player*& owner)
    {
        if (!caster || !spellInfo || IsResolvingResonanceReaction())
            return nullptr;

        owner = GetResonanceGuardianSideOwner(caster);
        ResonanceTeamData* data = owner ? owner->CustomData.Get<ResonanceTeamData>(RESONANCE_DATA_KEY) : nullptr;
        return data ? data->FindPending(caster->GetGUID(), spellInfo->Id, ResonanceNowMs()) : nullptr;
    }

    // Starts the reaction on the Signal's first hit. Hostile reactions wait for the hit on their target.
    void ResolveFirstHit(Player* owner, Unit* caster, Unit* hitUnit, ResonancePendingSignal& pending, uint32 amount,
        bool anyTarget)
    {
        if (pending.firstHitDone || (!anyTarget && hitUnit->GetGUID() != pending.targetGuid))
            return;

        pending.firstHitDone = true;
        QueueResonanceReaction(owner, caster, pending, amount);
    }

    // Applies a pending Signal's multiplier and hit-time reaction to a damage hit. Returns true for a Crush hit, which
    // already ignores all armor.
    template <typename T>
    bool ApplySignalToDamage(Unit* attacker, Unit* target, T& damage, SpellInfo const* spellInfo)
    {
        Player* owner = nullptr;
        ResonancePendingSignal* pending = FindPendingSignal(attacker, spellInfo, owner);
        if (!pending)
            return false;

        int32 scaled = int32(std::min<float>(damage * pending->multiplier, float(INT32_MAX)));
        scaled = AdjustResonanceSignalDamage(*pending, attacker, target, scaled, spellInfo);
        damage = T(std::max(scaled, 0));
        ResolveFirstHit(owner, attacker, target, *pending, uint32(damage), false);
        return pending->reaction == RESONANCE_REACTION_CRUSH;
    }

    // Break: the hit ignores part of the target's armor. The hooks run before armor, so the damage is scaled by how
    // much less armor would take: armor takes r = A / (A + K), and with a share s ignored (1-s)A / ((1-s)A + K).
    template <typename T>
    void ApplyBreakArmorShred(Unit* attacker, Unit* target, T& damage, SpellInfo const* spellInfo)
    {
        if (spellInfo && !Unit::IsDamageReducedByArmor(spellInfo->GetSchoolMask(), spellInfo))
            return;

        uint32 const reduced = Unit::CalcArmorReducedDamage(attacker, target, uint32(damage), spellInfo);
        if (!reduced || reduced >= uint32(damage))
            return;

        float const taken = 1.0f - float(reduced) / float(damage);
        float const ratio = taken / (1.0f - taken) * (1.0f - RESONANCE_BREAK_ARMOR_IGNORE);
        float const takenIgnored = ratio / (ratio + 1.0f);
        damage = T(damage * (1.0f - takenIgnored) / (1.0f - taken));
    }

    // What the target's resonance state does to a team hit on it: Break's armor shred on physical hits, Penance's
    // splash on holy hits, Second Wind's heal for the hitter.
    template <typename T>
    void ApplyTeamHitEffects(Unit* attacker, Unit* target, T& damage, SpellInfo const* spellInfo, bool physical,
        bool crushHit, bool direct)
    {
        if (!damage || IsResolvingResonanceReaction())
            return;

        Player* owner = ResolveResonanceTeam(attacker);
        ResonanceTeamData const* data = owner ? owner->CustomData.Get<ResonanceTeamData>(RESONANCE_DATA_KEY) : nullptr;
        ResonanceTargetState const* state = data ? data->GetTarget(target->GetGUID()) : nullptr;
        if (!state)
            return;

        uint32 const nowMs = ResonanceNowMs();
        if (physical && !crushHit && state->IsActive(RESONANCE_BREAK, nowMs))
            ApplyBreakArmorShred(attacker, target, damage, spellInfo);

        if (spellInfo && (spellInfo->GetSchoolMask() & SPELL_SCHOOL_MASK_HOLY) && state->penanceUntilMs > nowMs)
            QueueResonanceSplash(owner, attacker, target, spellInfo, uint32(damage));

        if (direct && state->secondWindUntilMs > nowMs)
            QueueResonanceLeech(attacker, state->secondWindSpellId, uint32(damage * RESONANCE_SECOND_WIND_LEECH));
    }

    // Bastion: an enemy's hits on the team are weakened.
    template <typename T>
    void ApplyBastion(Unit* attacker, Unit* victim, T& damage)
    {
        if (!attacker || !victim)
            return;

        Player* owner = GetResonanceGuardianSideOwner(victim);
        if (!owner)
            owner = victim->GetCharmerOrOwnerPlayerOrPlayerItself();

        ResonanceTeamData const* data = owner ? owner->CustomData.Get<ResonanceTeamData>(RESONANCE_DATA_KEY) : nullptr;
        if (!data || !IsResonanceTeamMember(owner, victim))
            return;

        ResonanceTargetState const* state = data->GetTarget(attacker->GetGUID());
        if (state && state->bastionUntilMs > ResonanceNowMs())
            damage = T(damage * RESONANCE_BASTION_FACTOR);
    }

    // Superconduct: the team's physical damage to the target is raised.
    template <typename T>
    void ApplySuperconduct(Unit* attacker, Unit* target, T& damage, bool physical)
    {
        if (!physical)
            return;

        Player* owner = ResolveResonanceTeam(attacker);
        ResonanceTeamData const* data = owner ? owner->CustomData.Get<ResonanceTeamData>(RESONANCE_DATA_KEY) : nullptr;
        if (data && data->IsSuperconducted(target->GetGUID(), ResonanceNowMs()))
            damage = T(damage * RESONANCE_SUPERCONDUCT_FACTOR);
    }

    bool IsPhysical(SpellInfo const* spellInfo)
    {
        return spellInfo && (spellInfo->GetSchoolMask() & SPELL_SCHOOL_MASK_NORMAL);
    }

    std::string FormatStatus(char const* name, float buildup, uint32 activeUntilMs, uint32 nowMs)
    {
        if (activeUntilMs > nowMs)
            return Acore::StringFormat("|cff00ff00{} ({:.1f}s)|r", name, (activeUntilMs - nowMs) / 1000.0f);

        return Acore::StringFormat("{} {:.0f}%", name, buildup);
    }
}

class CaptureResonanceUnitScript : public UnitScript
{
public:
    CaptureResonanceUnitScript() : UnitScript("CaptureResonanceUnitScript", true, {
        UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN,
        UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK,
        UNITHOOK_MODIFY_MELEE_DAMAGE,
        UNITHOOK_MODIFY_HEAL_RECEIVED,
        UNITHOOK_ON_AURA_APPLY
    }) { }

    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& damage, SpellInfo const* spellInfo) override
    {
        if (damage <= 0)
            return;

        bool const crushHit = ApplySignalToDamage(attacker, target, damage, spellInfo);
        ApplySuperconduct(attacker, target, damage, IsPhysical(spellInfo));
        ApplyTeamHitEffects(attacker, target, damage, spellInfo, IsPhysical(spellInfo), crushHit, true);
        ApplyBastion(attacker, target, damage);
        RecordHostile(attacker, target, spellInfo, ResonanceHit::Direct);
    }

    // Also called for heal-over-time ticks; IsResonanceEnemy filters those out.
    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage,
        SpellInfo const* spellInfo) override
    {
        if (!damage)
            return;

        bool const crushHit = ApplySignalToDamage(attacker, target, damage, spellInfo);
        ApplySuperconduct(attacker, target, damage, IsPhysical(spellInfo));
        ApplyTeamHitEffects(attacker, target, damage, spellInfo, IsPhysical(spellInfo), crushHit, false);
        ApplyBastion(attacker, target, damage);
        RecordHostile(attacker, target, spellInfo, ResonanceHit::Periodic);
    }

    // Runs before the hit/miss roll, so missed swings build Break too; the rate is low enough not to matter.
    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& damage) override
    {
        if (!damage)
            return;

        ApplySuperconduct(attacker, target, damage, true);
        ApplyTeamHitEffects(attacker, target, damage, nullptr, true, false, true);
        ApplyBastion(attacker, target, damage);

        Player* owner = ResolveResonanceTeam(attacker);
        if (!owner || !IsResonanceEnemy(owner, target))
            return;

        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetResonanceTeamData(owner);
        if (data->RecordHostileMelee(target, nowMs))
            AnnounceSignalReady(owner, *data, target, nowMs);
    }

    // Core call sites pass healer and receiver in either order, so any heal between two team members counts.
    void ModifyHealReceived(Unit* first, Unit* second, uint32& heal, SpellInfo const* spellInfo) override
    {
        if (!heal || !spellInfo)
            return;

        // Only the healer can match a pending Signal, so trying both is safe
        Player* signalOwner = nullptr;
        Unit* healer = first;
        ResonancePendingSignal* pending = FindPendingSignal(first, spellInfo, signalOwner);
        if (!pending)
        {
            healer = second;
            pending = FindPendingSignal(second, spellInfo, signalOwner);
        }

        if (pending)
        {
            heal = uint32(std::min<float>(heal * pending->multiplier, float(UINT32_MAX)));
            ResolveFirstHit(signalOwner, healer, healer == first ? second : first, *pending, heal, true);
        }

        Player* owner = ResolveResonanceTeam(first);
        if (!owner)
            owner = ResolveResonanceTeam(second);

        if (!owner || !IsResonanceTeamMember(owner, first) || !IsResonanceTeamMember(owner, second))
            return;

        bool const periodic = !spellInfo->HasEffect(SPELL_EFFECT_HEAL)
            && (spellInfo->HasAura(SPELL_AURA_PERIODIC_HEAL) || spellInfo->HasAura(SPELL_AURA_OBS_MOD_HEALTH));
        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetResonanceTeamData(owner);
        if (data->RecordTeamHeal(periodic ? ResonanceHit::Periodic : ResonanceHit::Direct, heal, nowMs))
            AnnounceAfterTeamStatus(owner, *data, nowMs);
    }

    void OnAuraApply(Unit* unit, Aura* aura) override
    {
        SpellInfo const* spellInfo = aura->GetSpellInfo();
        if (spellInfo->IsPassive())
            return;

        // An absorb Signal's shield is scaled once it exists
        Player* signalOwner = nullptr;
        if (ResonancePendingSignal* pending = FindPendingSignal(aura->GetCaster(), spellInfo, signalOwner))
        {
            uint32 absorbed = 0;
            for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            {
                AuraEffect* effect = aura->GetEffect(i);
                if (!effect || effect->GetAuraType() != SPELL_AURA_SCHOOL_ABSORB)
                    continue;

                effect->ChangeAmount(int32(effect->GetAmount() * pending->multiplier));
                absorbed += uint32(std::max(effect->GetAmount(), 0));
            }

            if (absorbed)
                ResolveFirstHit(signalOwner, aura->GetCaster(), unit, *pending, absorbed, true);
        }

        Player* owner = ResolveResonanceTeam(aura->GetCaster());
        if (!owner)
            return;

        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetResonanceTeamData(owner);
        if (IsResonanceEnemy(owner, unit))
        {
            if (data->RecordHostileSpell(unit, spellInfo, ResonanceHit::AuraApplied, nowMs))
                AnnounceSignalReady(owner, *data, unit, nowMs);
        }
        // Permanent auras (totem and paladin auras) would hold team statuses up forever
        else if (aura->GetMaxDuration() > 0 && IsResonanceTeamMember(owner, unit))
        {
            if (data->RecordTeamSpell(spellInfo, ResonanceHit::AuraApplied, nowMs))
                AnnounceAfterTeamStatus(owner, *data, nowMs);
        }
    }
};

// Non-aura effects (knockback, interrupt, dispel) have no per-target hit hook; count them when cast at a unit.
class CaptureResonanceSpellScript : public AllSpellScript
{
public:
    CaptureResonanceSpellScript() : AllSpellScript("CaptureResonanceSpellScript", { ALLSPELLHOOK_ON_CAST }) { }

    void OnSpellCast(Spell* spell, Unit* caster, SpellInfo const* spellInfo, bool /*skipCheck*/) override
    {
        ResonanceSpellProfile const& profile = GetResonanceSpellProfile(spellInfo);
        if (!profile.castControlMask && !profile.castTeamMask)
            return;

        Unit* target = spell->m_targets.GetUnitTarget();
        Player* owner = ResolveResonanceTeam(caster);
        if (!target || !owner)
            return;

        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetResonanceTeamData(owner);
        if (IsResonanceEnemy(owner, target))
        {
            if (data->RecordHostileSpell(target, spellInfo, ResonanceHit::Cast, nowMs))
                AnnounceSignalReady(owner, *data, target, nowMs);
        }
        else if (IsResonanceTeamMember(owner, target))
        {
            if (data->RecordTeamSpell(spellInfo, ResonanceHit::Cast, nowMs))
                AnnounceAfterTeamStatus(owner, *data, nowMs);
        }
    }
};

class CaptureResonanceWorldScript : public WorldScript
{
public:
    CaptureResonanceWorldScript() : WorldScript("CaptureResonanceWorldScript", {
        WORLDHOOK_ON_AFTER_CONFIG_LOAD,
        WORLDHOOK_ON_STARTUP
    }) { }

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        LoadResonanceConfig();
    }

    void OnStartup() override
    {
        BuildResonanceSpellProfiles();
    }
};

namespace
{
    constexpr char ADDON_STATE_KEY[] = "CaptureResonanceAddon";
    constexpr uint32 ADDON_STATE_INTERVAL_MS = 500;

    // Last RSTATE sent to the player, so an unchanged state is not resent.
    class ResonanceAddonState : public DataMap::Base
    {
    public:
        std::string LastPayload;
        std::string LastUnits;
        uint32 UnitsSeq = 0;
        int32 Timer = 0;
    };

    // Nameplate range in 3.3.5; units beyond it have no plate to draw on.
    constexpr float ADDON_UNITS_RANGE = 40.0f;
    constexpr std::size_t ADDON_UNITS_MAX = 8;
    // Client-side cap on addon messages; the "CCAPTURE\t" prefix and the RUNITS header fit in the rest.
    constexpr std::size_t ADDON_MESSAGE_MAX = 255;
    constexpr std::size_t ADDON_UNITS_HEADER_MAX = 32;

    // "<id>=<deciseconds left>" for active statuses and "<id>~<buildup %>" for filling ones, comma separated.
    // msLeft(i) is 0 for an inactive status.
    template <typename MsLeft, typename Buildup>
    std::string FormatAddonStatuses(uint8 count, MsLeft msLeft, Buildup buildup)
    {
        std::string out;
        for (uint8 i = 0; i < count; ++i)
        {
            uint32 const left = msLeft(i);
            float const filled = buildup(i);
            if (!left && filled <= 0.0f)
                continue;

            if (!out.empty())
                out += ',';

            out += left ? Acore::StringFormat("{}={}", i, left / 100) : Acore::StringFormat("{}~{:.0f}", i, filled);
        }

        return out;
    }

    // RSTATE:<chain>:<chain ds left>:<ready slot or -1>:<ready reaction>:<team statuses>:<target statuses>:
    //        <every ready guardian: slot=reaction, comma separated>:<target>
    std::string BuildAddonState(Player* owner, ResonanceTeamData const& data, uint32 nowMs)
    {
        std::vector<CapturedGuardianSignal> const signals = GetCapturedGuardianSignals(owner);
        Unit* target = ResolveSignalTarget(owner, signals);

        bool const chainLive = data.IsChainLive(nowMs);
        std::string payload = Acore::StringFormat("RSTATE:{}:{}:", chainLive ? data.ChainCount : 0,
            chainLive ? (data.ChainUntilMs - nowMs) / 100 : 0);

        std::optional<SignalChoice> choice;
        if (target)
            choice = FindSignal(owner, data, signals, target, nowMs);

        payload += choice ? Acore::StringFormat("{}:{}:", choice->slot, ResonanceReactionName(choice->route->reaction))
                          : std::string("-1::");

        payload += FormatAddonStatuses(RESONANCE_TEAM_STATUS_COUNT,
            [&](uint8 i) { return data.TeamActiveUntilMs[i] > nowMs ? data.TeamActiveUntilMs[i] - nowMs : 0; },
            [&](uint8 i) { return data.GetTeamBuildup(ResonanceTeamStatus(i), nowMs); });
        payload += ':';

        if (ResonanceTargetState const* state = target ? data.GetTarget(target->GetGUID()) : nullptr)
            payload += FormatAddonStatuses(RESONANCE_STATUS_COUNT,
                [&](uint8 i) { return state->activeUntilMs[i] > nowMs ? state->activeUntilMs[i] - nowMs : 0; },
                [&](uint8 i) { return state->GetBuildup(ResonanceStatus(i), nowMs); });

        payload += ':';
        if (target)
        {
            std::string readyList;
            for (SignalChoice const& ready : ReadySignals(owner, data, signals, target, nowMs))
            {
                if (!readyList.empty())
                    readyList += ',';

                readyList += Acore::StringFormat("{}={}", ready.slot, ResonanceReactionName(ready.route->reaction));
            }

            payload += readyList + ':' + target->GetName();
        }
        else
            payload += ':';

        return payload;
    }
}

namespace
{
    // What a ready Signal would react with on this unit: "<slot>.<status id>", "<slot>.t<team status id>",
    // "<slot>.e" (any element) or "<slot>.c" (chain), or "-". Only enemy-status routes depend on the unit, so the
    // others are shown on the Signal target alone.
    std::string FormatUnitReady(Player* owner, ResonanceTeamData const& data,
        std::vector<CapturedGuardianSignal> const& signals, Unit* unit, Unit* signalTarget, uint32 nowMs)
    {
        std::optional<SignalChoice> const choice = FindSignal(owner, data, signals, unit, nowMs);
        if (!choice)
            return "-";

        ResonanceRoute const& route = *choice->route;
        switch (route.triggerType)
        {
            case ResonanceTrigger::Status:
                return Acore::StringFormat("{}.{}", choice->slot, route.trigger);
            case ResonanceTrigger::AnyElement:
                return Acore::StringFormat("{}.e", choice->slot);
            case ResonanceTrigger::TeamStatus:
                return unit == signalTarget ? Acore::StringFormat("{}.t{}", choice->slot, route.trigger) : "-";
            case ResonanceTrigger::Chain:
                return unit == signalTarget ? Acore::StringFormat("{}.c", choice->slot) : "-";
        }

        return "-";
    }

    // One entry per tagged enemy near the owner, nearest first:
    // <guid hex>/<health>/<max health>/<ready>/<statuses>/<name>
    std::vector<std::string> BuildAddonUnits(Player* owner, ResonanceTeamData const& data, uint32 nowMs)
    {
        std::vector<std::pair<float, Unit*>> units;
        for (auto const& [guid, state] : data.Targets)
        {
            Unit* unit = ObjectAccessor::GetUnit(*owner, guid);
            if (!unit || !unit->IsAlive() || !unit->IsInWorld())
                continue;

            float const dist = owner->GetDistance(unit);
            if (dist <= ADDON_UNITS_RANGE)
                units.emplace_back(dist, unit);
        }

        std::sort(units.begin(), units.end(), [](auto const& a, auto const& b) { return a.first < b.first; });

        std::vector<CapturedGuardianSignal> const signals = GetCapturedGuardianSignals(owner);
        Unit* signalTarget = ResolveSignalTarget(owner, signals);

        std::vector<std::string> entries;
        for (auto const& [dist, unit] : units)
        {
            ResonanceTargetState const* state = data.GetTarget(unit->GetGUID());
            std::string const statuses = FormatAddonStatuses(RESONANCE_STATUS_COUNT,
                [&](uint8 i) { return state->activeUntilMs[i] > nowMs ? state->activeUntilMs[i] - nowMs : 0; },
                [&](uint8 i) { return state->GetBuildup(ResonanceStatus(i), nowMs); });
            if (statuses.empty())
                continue;

            std::string name = unit->GetName();
            name.erase(std::remove(name.begin(), name.end(), ';'), name.end());

            entries.push_back(Acore::StringFormat("{:016X}/{}/{}/{}/{}/{}", unit->GetGUID().GetRawValue(),
                unit->GetHealth(), unit->GetMaxHealth(),
                FormatUnitReady(owner, data, signals, unit, signalTarget, nowMs), statuses, name));
            if (entries.size() >= ADDON_UNITS_MAX)
                break;
        }

        return entries;
    }

    // RUNITS:<seq>:<part>:<parts>:<entry>;<entry>... split so each message fits the addon message cap. The addon
    // replaces its unit list once every part of a seq arrived; an empty list is one part with no entries.
    void SendAddonUnits(Player* player, ResonanceAddonState& addonState, std::vector<std::string> const& entries)
    {
        std::string joined;
        for (std::string const& entry : entries)
            joined += entry + ';';

        if (joined == addonState.LastUnits)
            return;

        addonState.LastUnits = joined;
        addonState.UnitsSeq = (addonState.UnitsSeq + 1) % 1000;

        std::size_t const budget = ADDON_MESSAGE_MAX - ADDON_UNITS_HEADER_MAX;
        std::vector<std::string> parts(1);
        for (std::string const& entry : entries)
        {
            if (!parts.back().empty() && parts.back().size() + entry.size() + 1 > budget)
                parts.emplace_back();

            if (!parts.back().empty())
                parts.back() += ';';

            parts.back() += entry.substr(0, budget);
        }

        for (std::size_t i = 0; i < parts.size(); ++i)
            SendCapturedGuardianAddonMessage(player,
                Acore::StringFormat("RUNITS:{}:{}:{}:{}", addonState.UnitsSeq, i + 1, parts.size(), parts[i]));
    }
}

class CaptureResonancePlayerScript : public PlayerScript
{
public:
    CaptureResonancePlayerScript() : PlayerScript("CaptureResonancePlayerScript", { PLAYERHOOK_ON_UPDATE }) { }

    // Keeps the addon's status readout current while the player has a guardian team.
    void OnPlayerUpdate(Player* player, uint32 diff) override
    {
        if (!GetResonanceConfig().enabled)
            return;

        ResonanceTeamData const* data = player->CustomData.Get<ResonanceTeamData>(RESONANCE_DATA_KEY);
        if (!data)
            return;

        ResonanceAddonState* state = player->CustomData.GetDefault<ResonanceAddonState>(ADDON_STATE_KEY);
        state->Timer -= int32(diff);
        if (state->Timer > 0)
            return;

        state->Timer = ADDON_STATE_INTERVAL_MS;
        uint32 const nowMs = ResonanceNowMs();
        bool const active = HasActiveCapturedGuardian(player);
        std::string payload = active ? BuildAddonState(player, *data, nowMs) : std::string("RSTATE:0:0:-1:::::");
        if (payload != state->LastPayload)
        {
            SendCapturedGuardianAddonMessage(player, payload);
            state->LastPayload = std::move(payload);
        }

        SendAddonUnits(player, *state, active ? BuildAddonUnits(player, *data, nowMs) : std::vector<std::string>());
    }
};

std::string BuildResonanceSlotPayload(uint32 const* spells, uint8 spellCount, uint8 signalSlot)
{
    uint32 applies = 0;
    uint32 teamApplies = 0;
    for (uint8 i = 0; i < spellCount; ++i)
    {
        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spells[i]);
        applies |= GetResonanceSpellStatuses(spellInfo);
        teamApplies |= GetResonanceSpellTeamStatuses(spellInfo);
    }

    uint32 const signalSpell = signalSlot < spellCount ? spells[signalSlot] : 0;
    uint32 const signalKinds = GetResonanceSpellProfile(sSpellMgr->GetSpellInfo(signalSpell)).signalKindMask;
    ResonanceRouteSummary const routes = GetResonanceRouteSummary(signalKinds);

    // <signal spell>:<applies>:<team applies>:<triggers>:<team triggers>:<flags 1=any element 2=chain>:<leaves>:
    // <team leaves>:<signal spell slot 1-8, 0 = none>:<signal kinds, ResonanceBit(ResonanceSignalKind) set>
    return Acore::StringFormat("{}:{}:{}:{}:{}:{}:{}:{}:{}:{}", signalSpell, applies, teamApplies, routes.triggers,
        routes.teamTriggers, (routes.anyElement ? 1 : 0) | (routes.chain ? 2 : 0), routes.leaves, routes.teamLeaves,
        signalSpell ? signalSlot + 1 : 0, signalKinds);
}

bool HandleResonanceDebugCommand(ChatHandler* handler)
{
    if (!GetResonanceConfig().enabled)
    {
        handler->PSendSysMessage("{} Resonance is disabled.", RESONANCE_TAG);
        return true;
    }

    Player* player = handler->GetSession()->GetPlayer();
    ResonanceTeamData const* data = player->CustomData.Get<ResonanceTeamData>(RESONANCE_DATA_KEY);
    uint32 const nowMs = ResonanceNowMs();

    std::ostringstream team;
    for (uint8 i = 0; i < RESONANCE_TEAM_STATUS_COUNT; ++i)
    {
        ResonanceTeamStatus const status = ResonanceTeamStatus(i);
        team << (i ? ", " : "") << FormatStatus(ResonanceTeamStatusName(status),
            data ? data->GetTeamBuildup(status, nowMs) : 0.0f, data ? data->TeamActiveUntilMs[i] : 0, nowMs);
    }

    handler->PSendSysMessage("{} Team: {}", RESONANCE_TAG, team.str());

    if (data && data->IsChainLive(nowMs))
        handler->PSendSysMessage("{} Chain {} ({:.1f}s left)", RESONANCE_TAG, data->ChainCount,
            (data->ChainUntilMs - nowMs) / 1000.0f);

    Unit* target = handler->getSelectedUnit();
    if (!target || target == player)
    {
        handler->PSendSysMessage("{} Select an enemy to see its statuses.", RESONANCE_TAG);
        return true;
    }

    ResonanceTargetState const* state = data ? data->GetTarget(target->GetGUID()) : nullptr;
    std::ostringstream statuses;
    bool any = false;
    for (uint8 i = 0; state && i < RESONANCE_STATUS_COUNT; ++i)
    {
        ResonanceStatus const status = ResonanceStatus(i);
        float const buildup = state->GetBuildup(status, nowMs);
        if (buildup <= 0.0f && !state->IsActive(status, nowMs))
            continue;

        statuses << (any ? ", " : "") << FormatStatus(ResonanceStatusName(status), buildup,
            state->activeUntilMs[i], nowMs);
        any = true;
    }

    handler->PSendSysMessage("{} {}: {}", RESONANCE_TAG, target->GetName(), any ? statuses.str() : "no statuses");

    if (data && IsResonanceEnemy(player, target))
    {
        std::vector<CapturedGuardianSignal> const signals = GetCapturedGuardianSignals(player);
        if (std::optional<SignalChoice> choice = FindSignal(player, *data, signals, target, nowMs))
            handler->PSendSysMessage("{} Signal ready: {} - {}", RESONANCE_TAG, choice->guardian->GetName(),
                ResonanceReactionName(choice->route->reaction));
    }

    return true;
}

void GetResonanceWantedStatuses(Creature* guardian, Unit* target, uint32& teamMask, uint32& ownMask)
{
    teamMask = 0;
    ownMask = 0;

    Player* owner = GetCapturedGuardianOwner(guardian);
    if (!owner || !GetResonanceConfig().enabled || !IsResonanceEnemy(owner, target))
        return;

    for (CapturedGuardianSignal const& signal : GetCapturedGuardianSignals(owner))
    {
        uint32 const triggers = GetResonanceTriggerStatuses(
            GetResonanceSpellProfile(sSpellMgr->GetSpellInfo(signal.spellId)).signalKindMask);
        if (signal.guardianGuid == guardian->GetGUID())
            ownMask |= triggers;
        else
            teamMask |= triggers;
    }

    // Statuses already up don't need building
    ResonanceTeamData const* data = owner->CustomData.Get<ResonanceTeamData>(RESONANCE_DATA_KEY);
    ResonanceTargetState const* state = data ? data->GetTarget(target->GetGUID()) : nullptr;
    if (!state)
        return;

    uint32 const active = state->GetActiveMask(ResonanceNowMs());
    teamMask &= ~active;
    ownMask &= ~active;
}

bool HandleResonanceSignalCommand(ChatHandler* handler, Optional<uint8> spellSlot, Optional<uint8> guardianSlot)
{
    if (!GetResonanceConfig().enabled)
    {
        handler->PSendSysMessage("{} Resonance is disabled.", RESONANCE_TAG);
        return true;
    }

    Player* player = handler->GetSession()->GetPlayer();
    if (spellSlot)
        DesignateSignal(player, handler, *spellSlot, guardianSlot);
    else
        FireSignal(player, handler, std::nullopt);

    return true;
}

bool HandleResonanceFireCommand(ChatHandler* handler, Optional<uint8> guardianSlot)
{
    if (!GetResonanceConfig().enabled)
    {
        handler->PSendSysMessage("{} Resonance is disabled.", RESONANCE_TAG);
        return true;
    }

    FireSignal(handler->GetSession()->GetPlayer(), handler, guardianSlot);
    return true;
}

void AddSC_creature_capture_resonance()
{
    new CaptureResonanceUnitScript();
    new CaptureResonancePlayerScript();
    new CaptureResonanceSpellScript();
    new CaptureResonanceWorldScript();
}
