# DeskpanelLink strip protocol, version 2

The addon draws one row of solid-colour square blocks at the top-left corner of the game window. Each block's
red, green and blue carry three bytes, in that order. The bridge reads the centre pixel of each block.

## Strip

| Blocks | Content |
|--------|---------|
| 0 | sync 1: `D3 5A 1C` |
| 1 | sync 2: `2E A7 E4` |
| 2 to 99 | the frame: 294 bytes, 3 per block |

- A block is `size` × `size` physical pixels: 4 by default (a 400 × 4 strip), 3 to 16 with `/dpl size N`.
- The bridge measures the block size from the width of sync 1, so it follows the setting without being told.
- Sync colours match within ±2 per channel. Frame bytes must be exact; the checksum catches the rest.
- The addon draws a byte `v` as the colour `(v + 0.25) / 255`. Plain `v / 255` came out one step low for some
  values on the Forever client; the quarter step is exact whether the client rounds or truncates.

## Frame (294 bytes, numbers big-endian)

| Offset | Size | Field |
|--------|------|-------|
| 0 | 1 | protocol version, `2` |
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
| 292 | 1 | more flags: bit 0 = `/dpl auto` (the panel stays on the WoW page), bit 1 = on a flight path; the rest reserved, `0` |
| 293 | 1 | CRC-8 of bytes 0 to 292 |

**Items** are what's in the bags that could be sold as a material: not soulbound, not grey junk, not a weapon,
armour, bag, ammunition, quest item or key, and not on the player's `/dpl ignore` list. With more than 24 kinds,
the ones looted this session come first, then the biggest piles.

**The name slot** takes turns through the list, moving on every 0.3 s, so every name arrives within about 7 s.
The bridge remembers names between runs.

**Flags:** bit 0 in combat · bit 1 dead or ghost · bit 2 resting · bit 3 mounted · bits 4 to 7 session number
(0 to 15; `/dpl reset` adds one, so the bridge knows to start a new session).
The session's loot counts are kept by the addon and survive `/reload` and logging out.

**CRC-8:** polynomial `0x07`, initial value `0`, no reflection, no final XOR (CRC-8/SMBUS).
The check value for the ASCII text `123456789` is `0xF4`.

## What is not in the frame, and why

World of Warcraft: Forever hides the player's health and power, and the target's health, from addons at all times
(measured on build 1.60.1.71309). They cannot be encoded, so they are not here.

## Changing the protocol

Any change to the layout raises the version byte. The bridge drops frames whose version it doesn't know.
If colour management ever corrupts frame bytes (steady CRC errors with good sync), the planned answer is a
version that uses fewer bits per channel; it is not built.
