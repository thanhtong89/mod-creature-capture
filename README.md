# ![logo](https://raw.githubusercontent.com/azerothcore/azerothcore.github.io/master/images/logo-github.png) AzerothCore

## mod-creature-capture

### This is a module for [AzerothCore](http://www.azerothcore.org)

Capture NPCs and turn them into guardian companions that follow you, fight alongside you, and persist across sessions.

## Features

- **Capture creatures** - Target a creature and use `.capture` or the Tesseract item to make it your guardian
- **Tesseract item** - Use the Tesseract to summon, dismiss, view info, or release your guardian
- **Persistent guardians** - Your captured guardian is saved to the database and persists across logouts
- **Original AI preserved** - Guardians retain their original combat behavior (SmartAI, scripted abilities, etc.)
- **Cross-map support** - Guardians automatically respawn when you change maps
- **Configurable** - Adjust capture rules, guardian stats, and more via config

## Requirements

- AzerothCore with latest master branch

## Installation

1. Place the module in your `modules` folder:
   ```bash
   cd /path/to/azerothcore/modules
   git clone https://github.com/your-repo/mod-creature-capture.git
   ```

2. Re-run CMake and rebuild:
   ```bash
   cd build
   cmake ..
   make -j$(nproc)
   ```

3. Apply SQL files to your databases:
   - `data/sql/db-world/base/tesseract_item.sql` → world database
   - `data/sql/db-characters/base/character_guardian.sql` → characters database

4. Copy the config file:
   ```bash
   cp modules/mod-creature-capture/conf/mod_creature_capture.conf.dist etc/mod_creature_capture.conf
   ```

5. Restart worldserver

## Commands

| Command | Description |
|---------|-------------|
| `.capture` | Capture your targeted creature |
| `.capture dismiss` | Dismiss your current guardian |
| `.capture info` | Display information about your captured guardian |
| `.capture resonance` | Show your team's resonance statuses and those on your selected enemy |
| `.capture signal <1-8> [guardian 1-4]` | Make the spell in that slot the guardian's Signal (the targeted guardian, or the given guardian slot); `0` clears it. In the addon's guardian spellbook, right-click a spell instead |
| `.capture signal` | Fire the Signal that is ready against your selected enemy, or the one your team is fighting (bind it to a macro) |
| `.capture fire [guardian 1-4]` | Fire that guardian's Signal (or the first ready one) against the same enemy; several guardians can be ready at once |

## Tesseract Item

Players receive a **Tesseract** item (ID: 44807) when they first capture a creature. This item provides a gossip menu to:

- **Summon Guardian** - Bring out your captured companion
- **Dismiss Guardian** - Send your guardian away temporarily
- **Guardian Info** - View your guardian's stats and status
- **Release Guardian** - Permanently release your guardian (cannot be undone)

GMs can give the Tesseract manually: `.additem 44807`

## Configuration

Edit `mod_creature_capture.conf` to customize the module:

| Option | Default | Description |
|--------|---------|-------------|
| `CreatureCapture.Enable` | 1 | Enable/disable the module |
| `CreatureCapture.Announce` | 1 | Announce module to players on login |
| `CreatureCapture.GuardianDuration` | 0 | Guardian duration in seconds (0 = permanent) |
| `CreatureCapture.AllowElite` | 0 | Allow capturing elite creatures |
| `CreatureCapture.AllowRare` | 1 | Allow capturing rare creatures |
| `CreatureCapture.MaxLevelDiff` | 5 | Max level difference for capture |
| `CreatureCapture.MinCreatureLevel` | 1 | Minimum creature level that can be captured |
| `CreatureCapture.HealthPct` | 100 | Guardian health % of original creature |
| `CreatureCapture.DamagePct` | 100 | Guardian damage % of original creature |
| `CreatureCapture.Resonance.Enable` | 1 | Track resonance statuses built by your guardian team, and Signals |
| `CreatureCapture.Resonance.OwnerSpellsCount` | 1 | Your own spells, swings, pets and totems count towards the team |
| `CreatureCapture.Resonance.AoeBuildPct` | 40 | Buildup rate (%) of area spells |
| `CreatureCapture.Resonance.MultiSchoolPct` | 60 | Buildup rate (%) per school of multi-school spells |
| `CreatureCapture.Resonance.BossBuildPct` | 50 | Buildup rate (%) against bosses |
| `CreatureCapture.Resonance.WindowMs` | 10000 | Time after a Signal for the next one to continue the chain |
| `CreatureCapture.Resonance.SignalMultiplier` | 2.5 | Base Signal multiplier |
| `CreatureCapture.Resonance.ChainStepPct` | 15 | Bonus (%) per earlier chain link |
| `CreatureCapture.Resonance.ChainCap` | 5 | Most chain links counted for that bonus |

## How It Works

1. **Find a creature** you want to capture
2. **Target it** and use `.capture` or the Tesseract item
3. The creature becomes your **guardian companion**
4. Use the **Tesseract** item to manage your guardian
5. Your guardian **fights with you**, using its original abilities
6. Guardian **persists** across logouts and map changes

## Resonance and Signals

Your guardians' spells (and yours) build **statuses** on enemies from their school, mechanic and effects: Fire builds
Burn, Frost and slows build Chill, stuns apply Stagger, roots Pinned, knockbacks Airborne, and so on. Heals build
Recovery on your team, shields Ward, and haste or damage buffs Fervor. Check them with `.capture resonance`.

Give each guardian a **Signal**: right-click a spell in its spellbook (a star marks the Signal, and hovering it shows a
guide to that Signal's reactions and who sets them up, Shift for all of them; right-click it again to clear), or target
the guardian and use `.capture signal <spell slot>`. When a status that Signal reacts with is active you get a "Signal
ready" message; press your `.capture signal` macro and that guardian steps in and casts it instantly at extra strength.
The Signal uses up the status and leaves a new one, which another guardian's Signal can react with. Each link fired
within the chain window makes the next one stronger, and consecutive links have to come from different guardians, so
build a team whose Signals feed each other. Guardians never fire Signals on their own, but when choosing among their
spells they favour ones that build a status a teammate's Signal (or their own) is waiting for. A guardian still uses its
Signal spell in its normal rotation; firing the Signal ignores the spell's cooldown and then starts it again.

| Signal | Reacts with | Reaction | Effect | Leaves |
|---|---|---|---|---|
| Physical | Chill | Shatter | +50% (in place of a crit) | Bleed |
| Physical | Stagger | Crush | ignores armor | Break |
| Physical | Distracted (taunted) | Ambush | +50% | Bleed |
| Physical | Radiance | Nova | enemies within 8 yd take 50% as holy | Exposed |
| Fire | Poison | Combust | enemies within 8 yd take 40%, Poisoned ones the full hit | Burn |
| Fire | Bleed | Cauterize | your bleeds end; their remaining damage lands at once as fire | Burn |
| Fire | Flux | Flare | +35% | Burn |
| Frost | Burn | Thermal Shock | +75% | Chill |
| Frost | Airborne | Flash Freeze | roots the target for 3s | Stagger |
| Frost | Shock | Superconduct | target takes 20% more physical damage from your team for 6s | Exposed |
| Nature | Chill | Conduct | arcs to the 2 nearest enemies for 50% | Shock |
| Nature | Pinned | Overgrowth | thorns hit for 15% each second while the target stays rooted (5s) | Poison |
| Nature | Airborne | Skybolt | a second strike for 50% | Shock |
| Shadow | Terror | Nightmare | +40%, your fears on the target last 3s longer | Blight |
| Shadow | Bleed | Hemorrhage | heals you for 30% of the hit | Blight |
| Shadow | Radiance | Eclipse | +10% per chain link | Muted |
| Shadow | Break | Ruin | the target receives 50% less healing for 8s | Blight |
| Arcane | Muted | Overload | enemies within 8 yd take 40% | Flux |
| Arcane | Break | Fracture | +50% | Exposed |
| Arcane | any element but Break | Prismatic | uses up every element; +20% per element (up to 3) | Flux |
| Holy | Blight | Purge | +20%, heals your team for 10% of the hit | Radiance |
| Holy | Burn | Exorcised | holy damage over time, 60% of the hit over 6s; dispels one Magic buff | Radiance |
| Holy | Stagger | Penance | for 4s your team's holy damage to the target also hits enemies within 10 yd for 50% | Radiance |
| Holy | Recovery (team) | Smite | half your team's recent healing added as holy damage | Ward |
| Heal | Break | Second Wind | for 6s your team's hits on the target heal the hitter for 10% | Recovery (team) |
| Heal | a chain of 2+ | Encore | heals your whole team for half the heal | Ward |
| Absorb | Ward (team) | Bulwark | the shield bursts on the enemy for half its size | Stagger |
| Absorb | Break | Bastion | for 6s the target's hits on your team are 20% weaker | Ward (team) |

**Addon:** the Creature Capture addon shows a Signal panel once a summoned guardian has a Signal. It has a Signal button
(bind a key under Key Bindings > Creature Capture), the current chain and its time left, and the statuses on your Signal
target and team. Each guardian with a Signal gets a button beside its frame showing its Signal spell; when that Signal
is ready the button and frame glow and the button names the reaction, and clicking it (or its key under Key Bindings >
Creature Capture) fires that guardian's Signal. Several guardians can be ready at once, and their Signals can be fired
back to back. Each Signal pops up its reaction, multiplier and chain link. Hover a guardian frame to see what it
applies, what its Signal reacts with and leaves, and whether it sets up the next guardian's Signal (Complete when its
Signal leaves the status, Partial when only its spells build it, Broken otherwise); `/guardian chain` prints the same
for the whole team.

Enemies your team has tagged show their statuses as icons under their nameplates (turn enemy nameplates on with V): full
colour with a timer while active, dimmed with a fill bar while building. The status a ready Signal would react with
glows gold, and a star marks that enemy; Signals fire at your target, so target the starred enemy. Reactions pop up over
the enemy's nameplate. Team statuses (Recovery, Ward, Fervor) show as icons under the guardian frames; hover them for
what builds and uses each. `/guardian plates off` hides the nameplate icons. Nameplates carry no unit id in 3.3.5, so
the addon matches them by what you target or mouse over, else by name and health: look-alike enemies with different
statuses get no icons until you target or mouse over one, enemies beyond nameplate range get none, and addons that
restyle nameplates may misplace them.

To check addon changes without the game client, run `lua addon/tests/test_overlay.lua` (Lua 5.1, the client's
version): it loads the addon against WoW API stubs and drives the nameplate overlay.

A spell that fits several rows uses the first one listed. Exposed on the target and Fervor on your team each make a
Signal 25% stronger; against a boss whose Break is not active a Signal does half. A boss keeps its Break when a Signal
reacts with it, so the rest of the chain still hits at full strength. While Break is active your team's physical hits
ignore 30% of the target's armor.

## Capture Restrictions

- Creature must be alive
- Cannot capture pets, guardians, or summons
- Cannot capture bosses or world bosses
- Cannot capture creatures in combat with other players
- Cannot capture critters
- Elite/rare restrictions configurable
- Level difference restrictions configurable
- Must be within 30 yards of target

## Tips: NPCs That Work as Healers

Captured guardians retain their original SmartAI scripts. Not all NPCs with healing spells will heal **you** — many only heal themselves (e.g. Soulguard Adept 36620). The NPCs listed below have SmartAI scripts that trigger heals, buffs, shields, or dispels on **friendly targets**, meaning they will actively support you in combat.

### Classic Dungeons & World

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 1717 | Hamhock | Bloodlust |
| 1895 | Pyrewood Elder | Lesser Heal |
| 2170 | Blackwood Ursa | Rejuvenation |
| 2171 | Blackwood Shaman | Healing Wave |
| 2640 | Vilebranch Witch Doctor | Healing Wave |
| 2647 | Vilebranch Soul Eater | Dark Offering |
| 4427 | Ward Guardian | Healing Wave |
| 4467 | Vilebranch Soothsayer | Healing Wave |
| 4809 | Twilight Acolyte | Heal, Renew |
| 4820 | Blindlight Oracle | Heal, Renew |
| 4847 | Shadowforge Relic Hunter | Heal |
| 4852 | Stonevault Oracle | Healing Wave |
| 5650 | Sandfury Witch Doctor | Flash Heal |
| 5717 | Mijan | Renew |
| 7247 | Sandfury Soul Eater | Dark Offering |
| 7354 | Ragglesnout | Heal |
| 7795 | Hydromancer Velratha | Healing Wave |
| 7995 | Vile Priestess Hexx | Heal |
| 7996 | Qiaga the Keeper | Renew |

### Wailing Caverns

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 3669 | Lord Cobrahn | Healing Touch |
| 3670 | Lord Pythas | Healing Touch |
| 3671 | Lady Anacondra | Healing Touch |
| 3673 | Lord Serpentis | Healing Touch |
| 3840 | Druid of the Fang | Healing Touch |

### Scarlet Monastery

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 4292 | Scarlet Protector | Heal |
| 4296 | Scarlet Adept | Heal |
| 4299 | Scarlet Chaplain | PW:Shield, Renew |
| 4303 | Scarlet Abbot | Renew, Heal |

### Blackrock Depths / Spire

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 7608 | Murta Grimgut | Renew, PW:Shield, Heal |
| 8894 | Anvilrage Medic | PW:Fortitude, Heal |
| 8895 | Anvilrage Officer | Holy Light |
| 8896 | Shadowforge Peasant | Heal |
| 8898 | Anvilrage Marshal | Holy Light |
| 8902 | Shadowforge Citizen | Heal |
| 8904 | Shadowforge Senator | Fire Shield III |
| 8913 | Twilight Emissary | Fury of Ragnaros |
| 8914 | Twilight Bodyguard | Seal of Sacrifice |
| 8915 | TH Ambassador | Bloodlust |
| 9217 | Spirestone Lord Magus | Enlarge, Bloodlust |
| 11880 | Twilight Avenger | Vengeance |

### Stratholme / Scholomance

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 10420 | Crimson Initiate | Flash Heal, Renew |
| 10421 | Crimson Defender | Holy Light |
| 10423 | Crimson Priest | Heal |
| 10471 | Scholomance Acolyte | Dark Mending |
| 10917 | Aurius | Holy Light |
| 10949 | Silver Hand Disciple | Holy Light |

### Dire Maul

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 11461 | Warpwood Guardian | Regrowth |
| 11473 | Eldreth Spectre | Dark Offering |
| 14303 | Petrified Guardian | Regrowth |
| 14398 | Eldreth Darter | PW:Shield |

### Karazhan

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 16406 | Phantom Attendant | Shadow Rejuvenation |
| 16409 | Phantom Guest | Heal |
| 17007 | Lady Keira Berrybuck | Holy Light, Cleanse |

### TBC Dungeons & Raids

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 16053 | Korv | Heal |
| 16146 | Death Knight | Death Coil (heal) |
| 17084 | Avruu | Dark Mending |
| 17833 | Durnholde Warden | Heal, Dispel |
| 18093 | Tarren Mill Protector | Flash Heal, Cleanse |
| 18500 | Unliving Cleric | Heal, Renew |
| 18702 | Auchenai Necromancer | Shadow Mend |
| 20036 | Bloodwarder Squire | Flash of Light, Cleanse |
| 20766 | Bladespire Mystic | Healing Wave |
| 21224 | Tidewalker Depth-Seer | Healing Touch, Rejuvenation |
| 21270 | Cosmic Infuser | Heal |
| 21350 | Gronn-Priest | Heal, Renew |
| 22305 | Vekh | Heal |
| 22873 | Coilskar General | Free Friend |
| 22876 | Coilskar Soothsayer | Restoration |
| 22964 | Sister of Pleasure | Heal, PW:Shield |
| 23524 | Ashtongue Spiritbinder | Chain-Heal, Spirit Mend |

### Sunwell / Magister's Terrace

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 24684 | Sunblade Blood Knight | Holy Light |
| 25371 | Sunblade Dawn Priest | Renew |

### WotLK Dungeons

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 26639 | Drakkari Shaman | Chain Heal |
| 26728 | Mage Hunter Initiate | Renew |
| 26735 | Azure Scale-Binder | Heal |

### Battlegrounds

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 26803 | Horde Cleric | PW:Shield, Flash Heal |
| 26805 | Alliance Cleric | PW:Shield, Flash Heal |

### Ulduar

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 33355 | Misguided Nymph | Bind Life |
| 33525 | Mangrove Ent | Nourish, Tranquility |
| 33818 | Twilight Adherent | Greater Heal |
| 34198 | Iron Mender | Fuse Metal |
| 34267 | Parts Recovery Technician | Defense Matrix |

### Icecrown Citadel

| Entry | NPC Name | Abilities |
|-------|----------|-----------|
| 37571 | Darkfallen Advisor | Shroud of Protection, Shroud of Spell Warding |

## Credits

- AzerothCore: [Repository](https://github.com/azerothcore) | [Website](https://azerothcore.org/) | [Discord](https://discord.gg/gkt4y2x)

## License

This module is released under the [GNU AGPL v3](https://www.gnu.org/licenses/agpl-3.0.en.html) license.
