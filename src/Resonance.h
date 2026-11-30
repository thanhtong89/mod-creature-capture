/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 *
 * Resonance engine: tags spells by school/mechanic/effect and tracks the statuses a team builds on its enemies
 * and on itself. Knows nothing about captured guardians; ResonanceGuardian.cpp decides who is on a team and feeds
 * events in.
 */

#ifndef MOD_CREATURE_CAPTURE_RESONANCE_H
#define MOD_CREATURE_CAPTURE_RESONANCE_H

#include "DataMap.h"
#include "Define.h"
#include "ObjectGuid.h"

#include <array>
#include <unordered_map>

class SpellInfo;
class Unit;

// Statuses tracked per enemy. Element statuses fill a buildup gauge; control statuses apply at full when their
// effect lands. Order matters: the element block comes first (see IsElementStatus).
enum ResonanceStatus : uint8
{
    RESONANCE_BURN,
    RESONANCE_CHILL,
    RESONANCE_SHOCK,
    RESONANCE_POISON,
    RESONANCE_BLEED,
    RESONANCE_BLIGHT,
    RESONANCE_FLUX,
    RESONANCE_RADIANCE,
    RESONANCE_BREAK,

    RESONANCE_STAGGER,
    RESONANCE_PINNED,
    RESONANCE_AIRBORNE,
    RESONANCE_TERROR,
    RESONANCE_MUTED,
    RESONANCE_EXPOSED,
    RESONANCE_DISTRACTED,

    RESONANCE_STATUS_COUNT
};

// Statuses tracked on the team itself.
enum ResonanceTeamStatus : uint8
{
    RESONANCE_TEAM_RECOVERY,
    RESONANCE_TEAM_WARD,
    RESONANCE_TEAM_FERVOR,

    RESONANCE_TEAM_STATUS_COUNT
};

// How a spell reached its target; decides buildup amount and which of the spell's tags apply.
enum class ResonanceHit : uint8
{
    Direct,      // direct spell damage or heal
    Periodic,    // DoT or HoT tick
    AuraApplied, // an aura of the spell landed (control statuses, and element buildup for damage-free debuffs)
    Cast,        // the spell was cast at the target (non-aura effects: knockback, interrupt, dispel)
};

constexpr uint32 ResonanceBit(uint8 status) { return 1u << status; }

inline bool IsElementStatus(ResonanceStatus status) { return status <= RESONANCE_BREAK; }

char const* ResonanceStatusName(ResonanceStatus status);
char const* ResonanceTeamStatusName(ResonanceTeamStatus status);

// Tags derived from SpellInfo. Masks are ResonanceBit(status) sets.
struct ResonanceSpellProfile
{
    uint32 elementMask = 0;     // element statuses built by the spell's damage (or by its aura if it deals none)
    uint32 auraControlMask = 0; // control statuses applied when the spell's aura lands on an enemy
    uint32 castControlMask = 0; // control statuses applied by non-aura effects when cast at an enemy
    uint32 auraTeamMask = 0;    // team statuses applied when the spell's aura lands on a team member
    uint32 castTeamMask = 0;    // team statuses applied by non-aura effects when cast at a team member
    uint32 multiSchoolMask = 0; // school elements of a multi-school spell, built at the reduced rate
    bool   dealsDamage = false;
    bool   affectsArea = false;
};

// Profiles are built once at startup (SpellInfo is immutable afterwards) so lookups need no locking.
void BuildResonanceSpellProfiles();
ResonanceSpellProfile const& GetResonanceSpellProfile(SpellInfo const* spellInfo);

struct ResonanceConfig
{
    bool   enabled = true;
    bool   ownerSpellsCount = true;
    uint32 aoeBuildPct = 40;
    uint32 multiSchoolPct = 60;
    uint32 bossBuildPct = 50;

    void Load();
};

void LoadResonanceConfig();
ResonanceConfig const& GetResonanceConfig();

struct ResonanceTargetState
{
    std::array<float, RESONANCE_STATUS_COUNT>  buildup = {};
    std::array<uint32, RESONANCE_STATUS_COUNT> lastBuildMs = {};
    std::array<uint32, RESONANCE_STATUS_COUNT> activeUntilMs = {};
    // Diminishing returns for crowd-control statuses
    std::array<uint8, RESONANCE_STATUS_COUNT>  drCount = {};
    std::array<uint32, RESONANCE_STATUS_COUNT> drResetMs = {};
    uint32 lastTouchMs = 0;

    bool IsActive(ResonanceStatus status, uint32 nowMs) const { return activeUntilMs[status] > nowMs; }
    float GetBuildup(ResonanceStatus status, uint32 nowMs) const;
};

// One per team, stored on the team owner's CustomData.
class ResonanceTeamData : public DataMap::Base
{
public:
    std::unordered_map<ObjectGuid, ResonanceTargetState> Targets;
    std::array<float, RESONANCE_TEAM_STATUS_COUNT>  TeamBuildup = {};
    std::array<uint32, RESONANCE_TEAM_STATUS_COUNT> TeamLastBuildMs = {};
    std::array<uint32, RESONANCE_TEAM_STATUS_COUNT> TeamActiveUntilMs = {};

    // A team's spell reached a hostile target.
    void RecordHostileSpell(Unit* target, SpellInfo const* spellInfo, ResonanceHit hit, uint32 nowMs);
    // A team member's melee swing reached a hostile target.
    void RecordHostileMelee(Unit* target, uint32 nowMs);
    // A team's spell reached a team member.
    void RecordTeamSpell(SpellInfo const* spellInfo, ResonanceHit hit, uint32 nowMs);
    // A team member was healed by the team.
    void RecordTeamHeal(ResonanceHit hit, uint32 nowMs);

    ResonanceTargetState const* GetTarget(ObjectGuid guid) const;
    bool IsTeamActive(ResonanceTeamStatus status, uint32 nowMs) const { return TeamActiveUntilMs[status] > nowMs; }
    float GetTeamBuildup(ResonanceTeamStatus status, uint32 nowMs) const;

    // Drops targets nobody has touched recently; every status on them has expired by then.
    void Prune(uint32 nowMs);

private:
    ResonanceTargetState& TouchTarget(Unit* target, uint32 nowMs);
    uint32 _lastPruneMs = 0;
};

// Server uptime in ms (getMSTime); statuses are short-lived so wraparound after ~49 days is harmless.
uint32 ResonanceNowMs();

#endif
