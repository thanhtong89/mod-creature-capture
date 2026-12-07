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
#include <vector>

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

// What a Signal spell is, for picking reaction routes. Damaging spells take their school(s); a spell can be several.
enum ResonanceSignalKind : uint8
{
    RESONANCE_SIGNAL_PHYSICAL,
    RESONANCE_SIGNAL_FIRE,
    RESONANCE_SIGNAL_FROST,
    RESONANCE_SIGNAL_NATURE,
    RESONANCE_SIGNAL_SHADOW,
    RESONANCE_SIGNAL_ARCANE,
    RESONANCE_SIGNAL_HOLY,
    RESONANCE_SIGNAL_HEAL,
    RESONANCE_SIGNAL_ABSORB,

    RESONANCE_SIGNAL_KIND_COUNT
};

enum ResonanceReaction : uint8
{
    RESONANCE_REACTION_SHATTER,
    RESONANCE_REACTION_CRUSH,
    RESONANCE_REACTION_AMBUSH,
    RESONANCE_REACTION_COMBUST,
    RESONANCE_REACTION_CAUTERIZE,
    RESONANCE_REACTION_FLARE,
    RESONANCE_REACTION_THERMAL_SHOCK,
    RESONANCE_REACTION_FLASH_FREEZE,
    RESONANCE_REACTION_SUPERCONDUCT,
    RESONANCE_REACTION_CONDUCT,
    RESONANCE_REACTION_OVERGROWTH,
    RESONANCE_REACTION_SKYBOLT,
    RESONANCE_REACTION_NIGHTMARE,
    RESONANCE_REACTION_HEMORRHAGE,
    RESONANCE_REACTION_ECLIPSE,
    RESONANCE_REACTION_OVERLOAD,
    RESONANCE_REACTION_PRISMATIC,
    RESONANCE_REACTION_PURGE,
    RESONANCE_REACTION_SMITE,
    RESONANCE_REACTION_ENCORE,
    RESONANCE_REACTION_BULWARK,
    RESONANCE_REACTION_EXORCISED,
    RESONANCE_REACTION_PENANCE,
    RESONANCE_REACTION_NOVA,
    RESONANCE_REACTION_FRACTURE,
    RESONANCE_REACTION_RUIN,
    RESONANCE_REACTION_SECOND_WIND,
    RESONANCE_REACTION_BASTION,

    RESONANCE_REACTION_COUNT
};

// What has to hold for a route to fire.
enum class ResonanceTrigger : uint8
{
    Status,     // an enemy status is active (consumed)
    TeamStatus, // a team status is active (consumed)
    AnyElement, // any enemy element status is active (all active elements consumed)
    Chain,      // the chain has at least ResonanceRoute::trigger links (nothing consumed)
};

constexpr uint32 ResonanceBit(uint8 status) { return 1u << status; }

inline bool IsElementStatus(ResonanceStatus status) { return status <= RESONANCE_BREAK; }
// What Prismatic ("any element") reacts with and uses up. Break is a broken defence rather than an element.
inline bool IsPrismaticStatus(ResonanceStatus status) { return status < RESONANCE_BREAK; }

char const* ResonanceStatusName(ResonanceStatus status);
char const* ResonanceTeamStatusName(ResonanceTeamStatus status);
char const* ResonanceReactionName(ResonanceReaction reaction);
char const* ResonanceSignalKindName(ResonanceSignalKind kind);

// One row of the reaction table. Outputs are applied at full when the Signal fires; COUNT values mean none.
struct ResonanceRoute
{
    ResonanceSignalKind kind;
    ResonanceTrigger    triggerType;
    uint8               trigger;    // ResonanceStatus, ResonanceTeamStatus or chain length, per triggerType
    ResonanceReaction   reaction;
    ResonanceStatus     output;
    ResonanceTeamStatus teamOutput;
};

// Tags derived from SpellInfo. Masks are ResonanceBit(status) sets.
struct ResonanceSpellProfile
{
    uint32 elementMask = 0;     // element statuses built by the spell's damage (or by its aura if it deals none)
    uint32 auraControlMask = 0; // control statuses applied when the spell's aura lands on an enemy
    uint32 castControlMask = 0; // control statuses applied by non-aura effects when cast at an enemy
    uint32 auraTeamMask = 0;    // team statuses applied when the spell's aura lands on a team member
    uint32 castTeamMask = 0;    // team statuses applied by non-aura effects when cast at a team member
    uint32 multiSchoolMask = 0; // school elements of a multi-school spell, built at the reduced rate
    uint32 signalKindMask = 0;  // ResonanceBit(ResonanceSignalKind) set; empty if the spell cannot be a Signal
    bool   dealsDamage = false;
    bool   affectsArea = false;
};

// Profiles are built once at startup (SpellInfo is immutable afterwards) so lookups need no locking.
void BuildResonanceSpellProfiles();
ResonanceSpellProfile const& GetResonanceSpellProfile(SpellInfo const* spellInfo);

// A Signal spell has to deal damage, heal or absorb.
bool IsResonanceSignalSpell(SpellInfo const* spellInfo);
// Enemy statuses (ResonanceBit set) the spell can build or apply.
uint32 GetResonanceSpellStatuses(SpellInfo const* spellInfo);
// Enemy statuses that trigger a route for a Signal of these kinds (single-status routes only).
uint32 GetResonanceTriggerStatuses(uint32 signalKindMask);
// Team statuses (ResonanceBit(ResonanceTeamStatus) set) the spell can build or apply.
uint32 GetResonanceSpellTeamStatuses(SpellInfo const* spellInfo);

// Every route a Signal of these kinds can take, summed up for the team chain readout.
struct ResonanceRouteSummary
{
    uint32 triggers = 0;     // enemy statuses it reacts with
    uint32 teamTriggers = 0; // team statuses it reacts with
    bool   anyElement = false;
    bool   chain = false;    // reacts with the chain itself (Encore)
    uint32 leaves = 0;       // enemy statuses it leaves
    uint32 teamLeaves = 0;   // team statuses it leaves
};
ResonanceRouteSummary GetResonanceRouteSummary(uint32 signalKindMask);

struct ResonanceConfig
{
    bool   enabled = true;
    bool   ownerSpellsCount = true;
    uint32 aoeBuildPct = 40;
    uint32 multiSchoolPct = 60;
    uint32 bossBuildPct = 50;
    uint32 windowMs = 10000;
    float  signalMultiplier = 2.5f;
    uint32 chainStepPct = 15;
    uint32 chainCap = 5;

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
    uint32 superconductUntilMs = 0; // Superconduct: the team's physical damage to this target is raised
    uint32 penanceUntilMs = 0;      // Penance: the team's holy damage to this target splashes to its neighbours
    uint32 secondWindUntilMs = 0;   // Second Wind: the team's hits on this target heal the hitter
    uint32 secondWindSpellId = 0;   // the Second Wind Signal, which the heals are credited to
    uint32 bastionUntilMs = 0;      // Bastion: this target's hits on the team are weakened

    bool IsActive(ResonanceStatus status, uint32 nowMs) const { return activeUntilMs[status] > nowMs; }
    float GetBuildup(ResonanceStatus status, uint32 nowMs) const;
    uint32 GetActiveMask(uint32 nowMs) const;
};

// How long a fired Signal's hits keep its multiplier (covers projectile travel and a few DoT/HoT ticks).
constexpr uint32 RESONANCE_SIGNAL_HIT_WINDOW_MS = 4000;

// A fired Signal whose hits are still landing; its caster's hits with that spell are multiplied until untilMs.
struct ResonancePendingSignal
{
    ObjectGuid casterGuid;
    ObjectGuid targetGuid;
    uint32 spellId = 0;
    float  multiplier = 1.0f;
    uint32 untilMs = 0;
    ResonanceReaction reaction = RESONANCE_REACTION_COUNT;
    uint8  chain = 0;          // link number of this Signal in its chain
    uint32 storedAmount = 0;   // Smite: team healing taken from the heal pool when the Signal fired
    bool   firstHitDone = false;

    bool Matches(ObjectGuid caster, uint32 spell, uint32 nowMs) const
    {
        return untilMs > nowMs && spellId == spell && casterGuid == caster;
    }
};

// Superconduct: the team's physical damage to the target is multiplied by this while it lasts.
constexpr float RESONANCE_SUPERCONDUCT_FACTOR = 1.2f;
// Break: share of the target's armor the team's physical hits ignore while it is active.
constexpr float RESONANCE_BREAK_ARMOR_IGNORE = 0.3f;
// Penance: the team's holy damage to the target also hits enemies this close to it, for this share.
constexpr float RESONANCE_PENANCE_RANGE = 10.0f;
constexpr float RESONANCE_PENANCE_SPLASH = 0.5f;
// Second Wind: share of each team hit on the target that heals the hitter.
constexpr float RESONANCE_SECOND_WIND_LEECH = 0.1f;
// Bastion: the target's damage to the team is multiplied by this while it lasts.
constexpr float RESONANCE_BASTION_FACTOR = 0.8f;

// One per team, stored on the team owner's CustomData.
class ResonanceTeamData : public DataMap::Base
{
public:
    std::unordered_map<ObjectGuid, ResonanceTargetState> Targets;
    std::array<float, RESONANCE_TEAM_STATUS_COUNT>  TeamBuildup = {};
    std::array<uint32, RESONANCE_TEAM_STATUS_COUNT> TeamLastBuildMs = {};
    std::array<uint32, RESONANCE_TEAM_STATUS_COUNT> TeamActiveUntilMs = {};
    // Healing the team did recently, which Smite converts into damage
    uint32 TeamHealPool = 0;
    uint32 TeamHealPoolMs = 0;

    // Signal chain: links fired so far, and when the chain breaks if no Signal follows.
    uint8  ChainCount = 0;
    uint32 ChainUntilMs = 0;
    ObjectGuid LastSignalCaster;
    // Fired Signals whose hits are still landing, at most one per guardian, so Signals fired in quick succession by
    // different guardians each keep their multiplier and reaction.
    std::vector<ResonancePendingSignal> Pending;

    // Last "Signal ready" announcement, so it is not repeated for the same guardian and reaction.
    ObjectGuid LastReadyCaster;
    ResonanceReaction LastReadyReaction = RESONANCE_REACTION_COUNT;
    uint32 LastReadyMs = 0;

    // Each Record* returns the statuses (enemy or team) that became active, as a ResonanceBit set.
    // A team's spell reached a hostile target.
    uint32 RecordHostileSpell(Unit* target, SpellInfo const* spellInfo, ResonanceHit hit, uint32 nowMs);
    // A team member's melee swing reached a hostile target.
    uint32 RecordHostileMelee(Unit* target, uint32 nowMs);
    // A team's spell reached a team member.
    uint32 RecordTeamSpell(SpellInfo const* spellInfo, ResonanceHit hit, uint32 nowMs);
    // A team member was healed by the team for this much.
    uint32 RecordTeamHeal(ResonanceHit hit, uint32 healed, uint32 nowMs);

    ResonanceTargetState const* GetTarget(ObjectGuid guid) const;
    bool IsTeamActive(ResonanceTeamStatus status, uint32 nowMs) const { return TeamActiveUntilMs[status] > nowMs; }
    float GetTeamBuildup(ResonanceTeamStatus status, uint32 nowMs) const;

    bool IsChainLive(uint32 nowMs) const { return ChainCount && ChainUntilMs > nowMs; }
    // First route in table order a Signal of these kinds can fire against the target, or nullptr.
    ResonanceRoute const* FindRoute(uint32 signalKindMask, ObjectGuid targetGuid, uint32 nowMs) const;
    // Fires a Signal: consumes the route's trigger, applies its outputs, extends the chain and records the pending
    // multiplier for the caster's hits. Returns the multiplier.
    float FireSignal(ResonanceRoute const& route, Unit* target, ObjectGuid casterGuid, uint32 spellId, uint32 nowMs);
    // The caster's pending Signal if this spell's hit belongs to it, else nullptr.
    ResonancePendingSignal* FindPending(ObjectGuid casterGuid, uint32 spellId, uint32 nowMs);
    // Multiplier for a hit by the caster with this spell: the pending Signal's, or 1.
    float GetSignalMultiplier(ObjectGuid casterGuid, uint32 spellId, uint32 nowMs) const;
    // True while Superconduct raises the team's physical damage to the target.
    bool IsSuperconducted(ObjectGuid targetGuid, uint32 nowMs) const;

    // Drops targets nobody has touched recently; every status on them has expired by then.
    void Prune(uint32 nowMs);

private:
    ResonanceTargetState& TouchTarget(Unit* target, uint32 nowMs);
    uint32 _lastPruneMs = 0;
};

// Server uptime in ms (getMSTime); statuses are short-lived so wraparound after ~49 days is harmless.
uint32 ResonanceNowMs();

#endif
