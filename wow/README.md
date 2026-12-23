# The WoW page: live farming stats from World of Warcraft: Forever

A tab on the panel that shows your level, zone, XP, gold, bag space, and a farming session: how long you've
been at it, gold earned, gold per hour, and what you're carrying that could be sold: for each kind of
material in your bags, how many, its auction-house price, what the pile is worth, and how many you've looted
this session and per hour. A tap on that list shows your professions instead: each one's level, its cap, and the
points gained this session.

**Display only.** The addon draws coloured blocks. The bridge reads those pixels off the screen and does nothing
else: it sends no input to the game, reads no game memory, and automates nothing. Keep it that way.

```
DeskpanelLink addon (draws a strip of coloured blocks, top-left of the game)
  → the Companion's bridge on the gaming PC (captures that corner, decodes it, adds session and price figures)
    → the aggregator (POST /api/v1/wow)
      → the panel's WoW page
```

Addons can't use the network, and their saved files are only written on `/reload` or logout, so pixels are the
only live way out. The strip's format is in [PROTOCOL.md](PROTOCOL.md).

**Not shown, and why:** health, mana/energy and the target's health. Forever hides those from addons at all
times, so there is nothing to encode.

![The WoW page: level and zone, XP, session gold, and the bags priced from the auction house](../docs/screenshots/wow.png)

## Set it up

1. **Addon.** Copy `addon/DeskpanelLink` into `World of Warcraft/_forever_/Interface/AddOns/`, then `/reload`.
   A thin row of coloured blocks appears in the top-left corner (472 × 4 pixels).
2. **Game window.** Use **windowed fullscreen**. Exclusive fullscreen can stop screen capture.
3. **Aggregator.** Add a token of your own to `aggregator/.env` and recreate the container:
   ```sh
   WOW_TOKEN=<a long random string, different from PANEL_TOKEN>
   ```
4. **The Companion**, on the PC that runs the game (Windows, Python 3.12 or newer). The bridge is part of the
   [Deskpanel Companion](../companion/README.md), a small tray app:
   ```
   cd companion
   pip install -r requirements.txt
   pythonw companion.py
   ```
   Tray icon → **Open settings file**. Fill in `server`, and under `wow`: `enabled` (`true`), `token` (the
   `WOW_TOKEN`), `auctionator_path` (use `/` in the path) and `auctionator_db_key`. Save, then **Reload settings**.
   The menu should say `WoW bridge: reading` while the game is up.
5. **Start it with Windows** (once, in a normal Command Prompt; adjust the path):
   ```
   schtasks /Create /TN DeskpanelCompanion /SC ONLOGON /TR "pythonw.exe C:\path\to\companion\companion.py"
   ```
   Remove it with `schtasks /Delete /TN DeskpanelCompanion`.

6. **Give it a tab.** Add a tab with one `wow` card to your layout, in the [screen editor](../docs/editor.md)
   or in `layout.json`:
   ```json
   {"name": "WoW", "cards": [{"id": "wow", "type": "wow", "at": [1, 1], "size": "4x6"}]}
   ```
   The panel needs firmware that knows the card; an older one shows `unknown card 'wow'`.

## On the panel

- **Top:** level, zone and subzone, a pill for flying (on a flight path), mounted, resting, in combat or dead, and the session's clock on
  the right, with a blue envelope beside it while unread mail is waiting (the minimap envelope: an auction sold,
  or expired). In combat the tile's edge beats red.
- **Left:** the XP bar (violet), with rested XP behind it (blue); gold earned (green, or
  red for a loss) and looted value, each with its per-hour rate. Rates appear after the session's first minute. The last fight's damage per second sits under them.
- **Money** is drawn in its coins' colours everywhere on the page: gold in gold, silver in grey, copper in brown.
  A pile worth `45s 20c` no longer looks like one worth `45g 20s`.
- **Right:** the eight most valuable piles in your bags: how many you have, the price each, the pile's value,
  how many you looted this session and per hour. A dash is an item Auctionator has no price for.
- **Tap the bags list** and it becomes **Professions**; tap again for the bags. A row for each profession the
  character has, the two main ones first: a bar of its level against its cap, the level and the cap, a green bonus
  when a lure or a racial is adding to it, and the points gained this session. At the cap the bar and the level turn
  yellow and the row says "at cap": time to see a trainer. The game doesn't say which cap is the last one, so a
  finished profession says it too. The panel starts on the bags list after a restart.

  ![The professions view: a bar, level and cap, bonus and session gains for each profession](../docs/screenshots/wow-professions.png)
- **Bottom:** free bag slots (yellow at 4 or fewer, red when full), bag value (everything listed or not), your purse,
  durability of your most worn item (yellow at 70 % or less, red at 40 % or less), and when the prices were last written.
- **In combat** one tile replaces the left and right ones: your stats down the left (strength, agility, stamina,
  intellect, spirit, melee attack power and crit, armor), the fight's clock, and your ammunition count (yellow at
  200 or fewer, red at 50 or fewer; absent with no ammunition equipped). When the fight ends it shows the fight's damage per second
  and damage (from the game's own damage meter) and the XP it earned for 8 seconds, then the farming tiles return.
  Under them, from the session's second fight on, a graph of each fight's damage per second (blue; the last 60
  fights, the weakest at the bottom and the best at the top) with the session's average across it (violet), and
  how the last fight did against the one before: green for more, red for less. Each character has its own.
  A fight is on the graph only if it earned XP, or took place in a dungeon, raid, battleground or scenario:
  something that aggroed while you rode past doesn't count. At the level cap, where no fight earns XP, all of them count.
  Forever hides the damage meter and the stats from addons during a fight, so nothing shows damage mid-fight and
  the stats are the ones from just before it. Health and mana are hidden always.
- **"WoW offline"** over a dimmed page: nothing from the bridge for 5 seconds. The game is closed, the strip is
  hidden or covered, or the bridge isn't running. The session clock stops after 30 seconds and carries on when
  you're back.

The panel asks for this data once a second while the WoW tab is on screen, and every 10 seconds otherwise, to
know whether the game is running: while it shows "WoW offline" the idle tour skips the WoW tab.

## In the game

| Command | |
|---------|-|
| `/dpl` | what's for sale in the bags, the session's loot counts, what's ignored, and this list |
| `/dpl ignore <itemID or shift-clicked link>` | never list this item (potions you keep, say) |
| `/dpl unignore <itemID or link>` | list it again |
| `/dpl auto` / `/dpl off` | `auto`: while the game is running the panel doesn't start its idle tour; left alone, it goes to the WoW tab and stays there. A tornado warning still takes the screen: the lock is off until the warning ends. `off` (the default): the tour runs as usual |
| `/dpl reset` | start a new session for this character: its loot counts, timer, gold earned and profession points gained start over |
| `/dpl hide` / `/dpl show` | hide the strip (the panel then shows "WoW offline") |
| `/dpl debug` | a readable box of what the strip is sending |
| `/dpl size <3-16>` | block size in pixels, if 4 reads badly on your screen |

**What gets listed** is automatic: everything in your bags that could be sold as a material. That leaves out
soulbound items, grey junk, weapons, armour, bags, ammunition, quest items and keys. The panel shows the ten
most valuable piles; the bag total counts all of them. The bank isn't included.

**Each character has its own session**: its own clock, gold earned, loot counts and profession points gained. Log into another one and
the panel shows that one's session, picked up where it left off; the first one's waits for you.

The session's loot counts survive `/reload` and logging out; only `/dpl reset` clears them. An item's name
reaches the panel a few seconds after it first lands in your bags (until then it shows as `Item 1234`).

## Prices

Prices come from [Auctionator](https://www.curseforge.com/wow/addons/auctionator)'s saved file. The game writes
that file only on `/reload`, logout or exit, so **after a scan, type `/reload`**. The bridge notices the new file
within a few seconds, and the panel shows how old the prices are.

- `auctionator_db_key` is the ruleset and faction, like `"PvE Horde"` (Forever has no realms).
- An item Auctionator has never seen: put its price in copper in `prices_override.json` next to
  the Companion's settings, like `{"6358": 150}`. Without a price an item is still listed, at the bottom, with no value.

## When it looks wrong

| You see | Check |
|---------|-------|
| "WoW offline" while playing | Is the strip visible (`/dpl show`)? Is another window covering the game's top-left corner? Is the Companion running, and what does its tray menu say? After updating the addon, update and restart the Companion too: the two must speak the same protocol version. |
| Nothing decodes | Quit the tray app, then `python companion.py --debug` (in `companion/`) prints every decoded frame and a good/bad count every 10 s. All bad with the strip visible: try `/dpl size 6`; turn off Night light and HDR, which change colours. The game window must be at least 472 pixels wide (more with a bigger block size). |
| The tray says `can't reach the server` | `server` or `wow.token` in the Companion's settings, or `WOW_TOKEN` isn't set on the aggregator |
| Prices missing or old | `/reload` after scanning; check `auctionator_path` and `auctionator_db_key` |
| An item you'd never sell is listed | `/dpl ignore` it |
| "No professions yet" on a character that has some | The addon, the Companion and the panel's firmware must all be from after professions were added. `/dpl debug` in the game lists what the addon reads |
| A profession's points gained look too low | They count from when the Companion first saw that profession in this session. `/dpl reset` starts them, and everything else in the session, over |
| Gold earned counts something that wasn't farming (a big purchase, mail from another character) | `/dpl reset` starts this character's session over |
| After updating the addon, loot counts start over at every login | The game reads an addon's file list only when it starts: quit the game fully and start it again, once |

Tests: see [the Companion](../companion/README.md#tests).

Designed with Claude (Anthropic), built with Claude Code.
