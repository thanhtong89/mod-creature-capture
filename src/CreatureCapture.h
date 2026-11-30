/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>
 * Released under GNU AGPL v3 license
 *
 * Interface between the capture core (mod_creature_capture.cpp) and the module's other source files.
 */

#ifndef MOD_CREATURE_CAPTURE_H
#define MOD_CREATURE_CAPTURE_H

class ChatHandler;
class Player;
class Unit;

// mod_creature_capture.cpp
// Owner of a summoned captured guardian, or nullptr if the unit is not one.
Player* GetCapturedGuardianOwner(Unit const* unit);
// True if the player has at least one captured guardian summoned.
bool HasActiveCapturedGuardian(Player* player);

// ResonanceGuardian.cpp
bool HandleResonanceDebugCommand(ChatHandler* handler);

#endif
