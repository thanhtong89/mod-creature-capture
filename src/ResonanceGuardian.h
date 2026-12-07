/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 *
 * Guardian-side resonance helpers shared by ResonanceGuardian.cpp (team resolution, hooks, Signals) and
 * ResonanceReactions.cpp (what each reaction does when its Signal lands).
 */

#ifndef MOD_CREATURE_CAPTURE_RESONANCE_GUARDIAN_H
#define MOD_CREATURE_CAPTURE_RESONANCE_GUARDIAN_H

#include "Define.h"

class Player;
class ResonanceTeamData;
class SpellInfo;
class Unit;
struct ResonancePendingSignal;

// ResonanceGuardian.cpp
// The player whose guardian team builds resonance from this unit's actions, or nullptr.
Player* ResolveResonanceTeam(Unit* unit);
// The owner of a captured guardian, or of a creature a captured guardian summoned (Signals' casters).
Player* GetResonanceGuardianSideOwner(Unit* unit);
bool IsResonanceTeamMember(Player* owner, Unit* unit);
// Statuses are tracked, and Signals fire, on non-player-controlled hostile creatures only.
bool IsResonanceEnemy(Player* owner, Unit* target);
ResonanceTeamData* GetResonanceTeamData(Player* owner);

// ResonanceReactions.cpp
// True while a reaction deals its own damage or healing, so the hooks don't apply the Signal multiplier again.
bool IsResolvingResonanceReaction();
// Hit-time part of a reaction, applied to each of the Signal's damage hits (Crush ignores armor).
int32 AdjustResonanceSignalDamage(ResonancePendingSignal const& pending, Unit* attacker, Unit* target, int32 damage,
    SpellInfo const* spellInfo);
// Runs the reaction's extra effect once, on the caster's next update, after its Signal's first hit. The amount is that
// hit's damage, heal or absorb after the Signal multiplier.
void QueueResonanceReaction(Player* owner, Unit* caster, ResonancePendingSignal const& pending, uint32 amount);
// Penance: on the caster's next update, enemies within range of the target take this share of a holy hit.
void QueueResonanceSplash(Player* owner, Unit* caster, Unit* target, SpellInfo const* spellInfo, uint32 amount);
// Second Wind: on the hitter's next update, heals it for this amount, credited to the Second Wind Signal's spell.
void QueueResonanceLeech(Unit* hitter, uint32 spellId, uint32 amount);

#endif
