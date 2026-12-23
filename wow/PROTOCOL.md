# DeskpanelLink strip protocol, version 5

The addon draws one row of solid-colour square blocks at the top-left corner of the game window. Each block's
red, green and blue carry three bytes, in that order. The bridge reads the centre pixel of each block.

## Strip

| Blocks | Content |
|--------|---------|
| 0 | sync 1: `D3 5A 1C` |
| 1 | sync 2: `2E A7 E4` |
| 2 to 117 | the frame: 348 bytes, 3 per block |

- A block is `size` × `size` physical pixels: 4 by default (a 472 × 4 strip), 3 to 16 with `/dpl size N`.
- The bridge measures the block size from the width of sync 1, so it follows the setting without being told.
- Sync colours match within ±2 per channel. Frame bytes must be exact; the checksum catches the rest.
- The addon draws a byte `v` as the colour `(v + 0.25) / 255`. Plain `v / 255` came out one step low for some
  values on the Forever client; the quarter step is exact whether the client rounds or truncates.

## Frame (348 bytes, numbers big-endian)

| Offset | Size | Field |
|--------|------|-------|
| 0 | 1 | protocol version, `5` |
| 1 | 1 | sequence: goes up by one (wrapping at 256) each time anything below changes |
| 2 | 1 | level |
| 3 | 4 | XP |
| 7 | 4 | XP needed for the level |
| 11 | 4 | rested XP |
| 15 | 4 | money, in copper |
| 19 | 1 | free bag slots (ordinary bags only: no quiver, ammo pouch or profession bag) |
| 20 | 1 | total bag slots (same bags) |
| 21 | 1 | flags (below) |
| 22 | 1 | durability of the most worn equipped item, 0 to 100 %; `255` = nothing with durability |
| 23 | 24 | zone name, ASCII, zero-padded; other bytes become `?` |
| 47 | 24 | subzone name, same |
| 71 | 4 | name slot: an item ID from the list below, `0` when the list is empty |
| 75 | 24 | name slot: that item's name, as the zone name (empty until the client has loaded it) |
| 99 | 1 | number of items that follow, 0 to 24 |
| 100 | 192 | 24 items, each: item ID (4 bytes), how many are in the bags (2), how many were looted this session (2). Counts stop at 65535. Unused slots are zero |
| 292 | 1 | more flags: bit 0 = `/dpl auto` (the panel stays on the WoW page), bit 1 = on a flight path, bit 2 = unread mail is waiting (the minimap envelope), bit 3 = in an instance (a dungeon, raid, battleground or scenario; an addon from before it leaves `0`); the rest reserved, `0` |
| 293 | 2 | damage per second in this fight, or in the last one once it's over; `0` before the first |
| 295 | 4 | that fight's damage |
| 299 | 10 | strength, agility, stamina, intellect, spirit: 2 bytes each, with gear and buffs |
| 309 | 2 | attack power (melee) |
| 311 | 2 | crit chance (melee), in tenths of a percent |
| 313 | 2 | armor |
| 315 | 2 | ammunition in the ammo slot; `65535` when there is none, or no such slot |
| 317 | 4 | character ID: a hash of the character's name and realm. It only tells one character from another, so the bridge can keep a session for each |
| 321 | 1 | how many professions the character has, 0 to 6 |
| 322 | 1 | profession slot: which one this frame holds, counting from 0 |
| 323 | 2 | profession slot: its level |
| 325 | 2 | profession slot: its cap, the level it can reach before more training |
| 327 | 2 | profession slot: its bonus (a lure, a racial), which the game adds on top of the level |
| 329 | 18 | profession slot: its name, as the zone name |
| 347 | 1 | CRC-8 of bytes 0 to 346 |

**Items** are what's in the bags that could be sold as a material: not soulbound, not grey junk, not a weapon,
armour, bag, ammunition, quest item or key, and not on the player's `/dpl ignore` list. With more than 24 kinds,
the ones looted this session come first, then the biggest piles.

**The name slot** takes turns through the list, moving on every 0.3 s, so every name arrives within about 7 s.
The bridge remembers names between runs.

**The profession slot** takes turns through the character's professions, in the game's order (the two main ones,
then the secondary ones), moving on with the name slot, so each arrives within about 2 s. The bridge puts them
together and remembers each one's level from the start of the session, for the points gained since. With no
professions the count is `0` and the slot is zeros. A value the client hides keeps its last readable reading.

**Flags:** bit 0 in combat · bit 1 dead or ghost · bit 2 resting · bit 3 mounted · bits 4 to 7 session number
(0 to 15; `/dpl reset` adds one, so the bridge knows to start a new session).
The session number and the loot counts are kept by the addon for each character, and survive `/reload` and logging out.

**The fight** comes from the game's own damage meter (`C_DamageMeter`, the current session, damage done, the
player's own row). Forever forbids addons the combat log, so the addon cannot add damage up itself.

**In combat** Forever hides the damage meter's figures and the stats from addons. The fight's two fields read `0`
until it ends; the stats and the ammunition keep their last readable value.

**CRC-8:** polynomial `0x07`, initial value `0`, no reflection, no final XOR (CRC-8/SMBUS).
The check value for the ASCII text `123456789` is `0xF4`.

## What is not in the frame, and why

World of Warcraft: Forever hides the player's health and power, and the target's health, from addons at all times
(measured on build 1.60.1.71309). They cannot be encoded, so they are not here. The combat log is closed to
addons too: registering for `COMBAT_LOG_EVENT_UNFILTERED` is refused.

## Changing the protocol

Any change to the layout raises the version byte. The bridge drops frames whose version it doesn't know.
If colour management ever corrupts frame bytes (steady CRC errors with good sync), the planned answer is a
version that uses fewer bits per channel; it is not built.
