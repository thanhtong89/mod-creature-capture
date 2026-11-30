/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 *
 * Connects the resonance engine to captured guardians: decides which units belong to a player's guardian team and
 * feeds their spell hits, auras, heals and melee swings into that team's ResonanceTeamData.
 */

#include "AllSpellScript.h"
#include "Chat.h"
#include "CreatureCapture.h"
#include "Player.h"
#include "Resonance.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "StringFormat.h"
#include "TemporarySummon.h"
#include "UnitScript.h"
#include "WorldScript.h"

#include <sstream>

namespace
{
    constexpr char RESONANCE_DATA_KEY[] = "CaptureResonance";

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

    void RecordHostile(Unit* attacker, Unit* target, SpellInfo const* spellInfo, ResonanceHit hit)
    {
        if (!spellInfo)
            return;

        Player* owner = ResolveTeamSource(attacker);
        if (!owner || !IsResonanceEnemy(owner, target))
            return;

        GetTeamData(owner)->RecordHostileSpell(target, spellInfo, hit, ResonanceNowMs());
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
        if (damage > 0)
            RecordHostile(attacker, target, spellInfo, ResonanceHit::Direct);
    }

    // Also called for heal-over-time ticks; IsResonanceEnemy filters those out.
    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage,
        SpellInfo const* spellInfo) override
    {
        if (damage > 0)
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

        GetTeamData(owner)->RecordHostileMelee(target, ResonanceNowMs());
    }

    // Core call sites pass healer and receiver in either order, so any heal between two team members counts.
    void ModifyHealReceived(Unit* first, Unit* second, uint32& heal, SpellInfo const* spellInfo) override
    {
        if (!heal || !spellInfo)
            return;

        Player* owner = ResolveTeamSource(first);
        if (!owner)
            owner = ResolveTeamSource(second);

        if (!owner || !IsTeamMember(owner, first) || !IsTeamMember(owner, second))
            return;

        bool const periodic = !spellInfo->HasEffect(SPELL_EFFECT_HEAL)
            && (spellInfo->HasAura(SPELL_AURA_PERIODIC_HEAL) || spellInfo->HasAura(SPELL_AURA_OBS_MOD_HEALTH));
        GetTeamData(owner)->RecordTeamHeal(periodic ? ResonanceHit::Periodic : ResonanceHit::Direct, ResonanceNowMs());
    }

    void OnAuraApply(Unit* unit, Aura* aura) override
    {
        SpellInfo const* spellInfo = aura->GetSpellInfo();
        if (spellInfo->IsPassive())
            return;

        Player* owner = ResolveTeamSource(aura->GetCaster());
        if (!owner)
            return;

        uint32 const nowMs = ResonanceNowMs();
        if (IsResonanceEnemy(owner, unit))
            GetTeamData(owner)->RecordHostileSpell(unit, spellInfo, ResonanceHit::AuraApplied, nowMs);
        // Permanent auras (totem and paladin auras) would hold team statuses up forever
        else if (aura->GetMaxDuration() > 0 && IsTeamMember(owner, unit))
            GetTeamData(owner)->RecordTeamSpell(spellInfo, ResonanceHit::AuraApplied, nowMs);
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
        if (IsResonanceEnemy(owner, target))
            GetTeamData(owner)->RecordHostileSpell(target, spellInfo, ResonanceHit::Cast, nowMs);
        else if (IsTeamMember(owner, target))
            GetTeamData(owner)->RecordTeamSpell(spellInfo, ResonanceHit::Cast, nowMs);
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
        handler->SendSysMessage("|cff66ccff[Resonance]|r Resonance is disabled.");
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

    handler->PSendSysMessage("|cff66ccff[Resonance]|r Team: {}", team.str());

    Unit* target = handler->getSelectedUnit();
    if (!target || target == player)
    {
        handler->SendSysMessage("|cff66ccff[Resonance]|r Select an enemy to see its statuses.");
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

    handler->PSendSysMessage("|cff66ccff[Resonance]|r {}: {}", target->GetName(), any ? statuses.str() : "no statuses");
    return true;
}

void AddSC_creature_capture_resonance()
{
    new CaptureResonanceUnitScript();
    new CaptureResonanceSpellScript();
    new CaptureResonanceWorldScript();
}
