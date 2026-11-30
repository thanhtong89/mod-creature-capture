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
#include "Resonance.h"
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

#include <optional>
#include <sstream>

namespace
{
    constexpr char RESONANCE_DATA_KEY[] = "CaptureResonance";
    constexpr char RESONANCE_TAG[] = "|cff66ccff[Resonance]|r";
    constexpr uint32 READY_REPEAT_MS = 10000; // the same guardian and reaction is announced again after this long

    // Owner of a captured guardian, or of a creature a captured guardian summoned.
    Player* GetGuardianSideOwner(Unit* unit)
    {
        if (Player* owner = GetCapturedGuardianOwner(unit))
            return owner;

        if (TempSummon* summon = unit->ToTempSummon())
            return GetCapturedGuardianOwner(summon->GetSummonerUnit());

        return nullptr;
    }

    // The player whose team builds resonance from this unit's actions.
    Player* ResolveTeamSource(Unit* unit)
    {
        if (!unit || !GetResonanceConfig().enabled)
            return nullptr;

        if (Player* owner = GetGuardianSideOwner(unit))
            return owner;

        if (!GetResonanceConfig().ownerSpellsCount)
            return nullptr;

        // The owner and the owner's own pets and totems
        Player* player = unit->GetCharmerOrOwnerPlayerOrPlayerItself();
        return player && HasActiveCapturedGuardian(player) ? player : nullptr;
    }

    bool IsTeamMember(Player* owner, Unit* unit)
    {
        return unit && (unit->GetCharmerOrOwnerPlayerOrPlayerItself() == owner || GetGuardianSideOwner(unit) == owner);
    }

    // Statuses are tracked on non-player-controlled creatures only (no PvP for now).
    bool IsResonanceEnemy(Player* owner, Unit* target)
    {
        return target && target->IsCreature() && target->IsAlive() && !target->IsControlledByPlayer()
            && !owner->IsFriendlyTo(target);
    }

    ResonanceTeamData* GetTeamData(Player* owner)
    {
        return owner->CustomData.GetDefault<ResonanceTeamData>(RESONANCE_DATA_KEY);
    }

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
        Creature* guardian = nullptr;
        SpellInfo const* spellInfo = nullptr;
        ResonanceRoute const* route = nullptr;
    };

    // First guardian in slot order whose Signal has a route against the target. Consecutive Signals have to come
    // from different guardians.
    std::optional<SignalChoice> FindSignal(Player* owner, ResonanceTeamData const& data,
        std::vector<CapturedGuardianSignal> const& signals, Unit* target, uint32 nowMs)
    {
        for (CapturedGuardianSignal const& signal : signals)
        {
            if (data.IsChainLive(nowMs) && signal.guardianGuid == data.LastSignalCaster)
                continue;

            Creature* guardian = ObjectAccessor::GetCreature(*owner, signal.guardianGuid);
            SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(signal.spellId);
            if (!guardian || !spellInfo || !CanCastSignal(guardian, spellInfo))
                continue;

            uint32 const kinds = GetResonanceSpellProfile(spellInfo).signalKindMask;
            if (ResonanceRoute const* route = data.FindRoute(kinds, target->GetGUID(), nowMs))
                return SignalChoice{ guardian, spellInfo, route };
        }

        return std::nullopt;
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

    void FireSignal(Player* owner, ChatHandler* handler)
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

        ResonanceTeamData* data = GetTeamData(owner);
        std::optional<SignalChoice> choice = FindSignal(owner, *data, signals, target, nowMs);
        if (!choice)
        {
            handler->PSendSysMessage("{} No Signal is ready against {}.", RESONANCE_TAG, target->GetName());
            return;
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

        AnnounceSignalReady(owner, *data, target, nowMs);
    }

    void DesignateSignal(Player* owner, ChatHandler* handler, uint8 spellSlot)
    {
        int8 const slot = GetSelectedCapturedGuardianSlot(owner);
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

        Player* owner = ResolveTeamSource(attacker);
        if (!owner || !IsResonanceEnemy(owner, target))
            return;

        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetTeamData(owner);
        if (data->RecordHostileSpell(target, spellInfo, hit, nowMs))
            AnnounceSignalReady(owner, *data, target, nowMs);
    }

    // Team statuses can open Signal routes too; check against whatever the Signal would target.
    void AnnounceAfterTeamStatus(Player* owner, ResonanceTeamData& data, uint32 nowMs)
    {
        if (Unit* target = ResolveSignalTarget(owner, GetCapturedGuardianSignals(owner)))
            AnnounceSignalReady(owner, data, target, nowMs);
    }

    // Multiplier for a hit by this caster with this spell: a pending Signal's, or 1.
    float SignalMultiplier(Unit* caster, SpellInfo const* spellInfo)
    {
        if (!caster || !spellInfo)
            return 1.0f;

        Player* owner = GetGuardianSideOwner(caster);
        ResonanceTeamData const* data = owner ? owner->CustomData.Get<ResonanceTeamData>(RESONANCE_DATA_KEY) : nullptr;
        if (!data)
            return 1.0f;

        return data->GetSignalMultiplier(caster->GetGUID(), spellInfo->Id, ResonanceNowMs());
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

        damage = int32(damage * SignalMultiplier(attacker, spellInfo));
        RecordHostile(attacker, target, spellInfo, ResonanceHit::Direct);
    }

    // Also called for heal-over-time ticks; IsResonanceEnemy filters those out.
    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage,
        SpellInfo const* spellInfo) override
    {
        if (!damage)
            return;

        damage = uint32(damage * SignalMultiplier(attacker, spellInfo));
        RecordHostile(attacker, target, spellInfo, ResonanceHit::Periodic);
    }

    // Runs before the hit/miss roll, so missed swings build Break too; the rate is low enough not to matter.
    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& damage) override
    {
        if (!damage)
            return;

        Player* owner = ResolveTeamSource(attacker);
        if (!owner || !IsResonanceEnemy(owner, target))
            return;

        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetTeamData(owner);
        if (data->RecordHostileMelee(target, nowMs))
            AnnounceSignalReady(owner, *data, target, nowMs);
    }

    // Core call sites pass healer and receiver in either order, so any heal between two team members counts.
    void ModifyHealReceived(Unit* first, Unit* second, uint32& heal, SpellInfo const* spellInfo) override
    {
        if (!heal || !spellInfo)
            return;

        // Only the healer can match a pending Signal, so trying both is safe
        float const multiplier = SignalMultiplier(first, spellInfo);
        heal = uint32(heal * (multiplier != 1.0f ? multiplier : SignalMultiplier(second, spellInfo)));

        Player* owner = ResolveTeamSource(first);
        if (!owner)
            owner = ResolveTeamSource(second);

        if (!owner || !IsTeamMember(owner, first) || !IsTeamMember(owner, second))
            return;

        bool const periodic = !spellInfo->HasEffect(SPELL_EFFECT_HEAL)
            && (spellInfo->HasAura(SPELL_AURA_PERIODIC_HEAL) || spellInfo->HasAura(SPELL_AURA_OBS_MOD_HEALTH));
        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetTeamData(owner);
        if (data->RecordTeamHeal(periodic ? ResonanceHit::Periodic : ResonanceHit::Direct, nowMs))
            AnnounceAfterTeamStatus(owner, *data, nowMs);
    }

    void OnAuraApply(Unit* unit, Aura* aura) override
    {
        SpellInfo const* spellInfo = aura->GetSpellInfo();
        if (spellInfo->IsPassive())
            return;

        // An absorb Signal's shield is scaled once it exists
        float const multiplier = SignalMultiplier(aura->GetCaster(), spellInfo);
        for (uint8 i = 0; multiplier != 1.0f && i < MAX_SPELL_EFFECTS; ++i)
            if (AuraEffect* effect = aura->GetEffect(i); effect && effect->GetAuraType() == SPELL_AURA_SCHOOL_ABSORB)
                effect->ChangeAmount(int32(effect->GetAmount() * multiplier));

        Player* owner = ResolveTeamSource(aura->GetCaster());
        if (!owner)
            return;

        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetTeamData(owner);
        if (IsResonanceEnemy(owner, unit))
        {
            if (data->RecordHostileSpell(unit, spellInfo, ResonanceHit::AuraApplied, nowMs))
                AnnounceSignalReady(owner, *data, unit, nowMs);
        }
        // Permanent auras (totem and paladin auras) would hold team statuses up forever
        else if (aura->GetMaxDuration() > 0 && IsTeamMember(owner, unit))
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
        Player* owner = ResolveTeamSource(caster);
        if (!target || !owner)
            return;

        uint32 const nowMs = ResonanceNowMs();
        ResonanceTeamData* data = GetTeamData(owner);
        if (IsResonanceEnemy(owner, target))
        {
            if (data->RecordHostileSpell(target, spellInfo, ResonanceHit::Cast, nowMs))
                AnnounceSignalReady(owner, *data, target, nowMs);
        }
        else if (IsTeamMember(owner, target))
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

bool HandleResonanceSignalCommand(ChatHandler* handler, Optional<uint8> spellSlot)
{
    if (!GetResonanceConfig().enabled)
    {
        handler->PSendSysMessage("{} Resonance is disabled.", RESONANCE_TAG);
        return true;
    }

    Player* player = handler->GetSession()->GetPlayer();
    if (spellSlot)
        DesignateSignal(player, handler, *spellSlot);
    else
        FireSignal(player, handler);

    return true;
}

void AddSC_creature_capture_resonance()
{
    new CaptureResonanceUnitScript();
    new CaptureResonanceSpellScript();
    new CaptureResonanceWorldScript();
}
