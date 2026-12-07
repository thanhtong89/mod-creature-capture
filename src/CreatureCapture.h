/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 *
 * Interface between the capture core (mod_creature_capture.cpp) and the module's other source files.
 */

#ifndef MOD_CREATURE_CAPTURE_H
#define MOD_CREATURE_CAPTURE_H

#include "Define.h"
#include "ObjectGuid.h"
#include "Optional.h"

#include <string>
#include <vector>

class ChatHandler;
class Creature;
class Player;
class Unit;

// Spell slot value meaning "no Signal spell designated".
constexpr uint8 GUARDIAN_NO_SIGNAL_SLOT = 0xFF;

// A summoned guardian with a designated Signal spell.
struct CapturedGuardianSignal
{
    uint8      slot = 0;
    ObjectGuid guardianGuid;
    uint32     spellId = 0;
};

// mod_creature_capture.cpp
// Owner of a summoned captured guardian, or nullptr if the unit is not one.
Player* GetCapturedGuardianOwner(Unit const* unit);
// True if the player has at least one captured guardian summoned.
bool HasActiveCapturedGuardian(Player* player);
// GUIDs of the player's summoned guardians, in slot order.
std::vector<ObjectGuid> GetSummonedCapturedGuardians(Player* player);
// Summoned guardians that have a Signal spell, in slot order.
std::vector<CapturedGuardianSignal> GetCapturedGuardianSignals(Player* player);
// Slot of the summoned guardian the player has selected, or -1.
int8 GetSelectedCapturedGuardianSlot(Player* player);
// True if the guardian slot (0-3) holds a guardian, summoned or stored.
bool IsCapturedGuardianSlotOccupied(Player* player, uint8 slot);
// Spell in a guardian's spell slot (0-7), or 0.
uint32 GetCapturedGuardianSpell(Player* player, uint8 slot, uint8 spellSlot);
// Designates a spell slot (0-7) as the guardian's Signal, or clears it with GUARDIAN_NO_SIGNAL_SLOT, and saves.
void SetCapturedGuardianSignalSlot(Player* player, uint8 slot, uint8 spellSlot);
// Puts a spell on the guardian AI's normal cooldown, lasting at least minMs.
void StartCapturedGuardianCooldown(Creature* guardian, uint32 spellId, uint32 minMs);
// Sends a message to the player's CreatureCapture addon (the prefix is added).
void SendCapturedGuardianAddonMessage(Player* player, std::string const& payload);

// ResonanceGuardian.cpp
bool HandleResonanceDebugCommand(ChatHandler* handler);
// Enemy statuses (ResonanceBit sets) worth building on the target: triggers of the team's Signals that are not
// active yet. Teammates' Signal triggers go to teamMask, the guardian's own Signal triggers to ownMask.
void GetResonanceWantedStatuses(Creature* guardian, Unit* target, uint32& teamMask, uint32& ownMask);
bool HandleResonanceSignalCommand(ChatHandler* handler, Optional<uint8> spellSlot, Optional<uint8> guardianSlot);
// .capture fire [guardian 1-4]: fires the first ready Signal, or that guardian's.
bool HandleResonanceFireCommand(ChatHandler* handler, Optional<uint8> guardianSlot);
// Fields of the addon RSLOT message after the slot: the Signal spell, the status masks of the team chain readout, the
// Signal's spell slot (1-8, 0 = none) and its Signal kinds.
std::string BuildResonanceSlotPayload(uint32 const* spells, uint8 spellCount, uint8 signalSlot);

#endif
