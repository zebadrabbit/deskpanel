# Deskpanel Companion

A small tray app for the Windows PC on your desk. It runs the actions that `button` cards on the panel name
(launch an app, open a folder, media controls, mute the mic), and it hosts the [WoW page](../wow/README.md)'s
bridge.

**It never sends input to anything.** No keystrokes, no mouse, no automation of a game: there is no such code in
it. Media controls go through Windows' media session, the microphone through its audio API. The WoW bridge inside
it is display only: it reads pixels off the screen and the Auctionator file, and posts to your Deskpanel server.

**The server can't tell the PC what to run.** A press carries an action's id and nothing else. What an id does
is written in the settings file on the PC.

## Install and run

There are two ways to run it. Both are the same app, and only one copy runs at a time.

**As one `.exe`, for a PC without Python.** Build it once, on any Windows PC that has Python 3.12 or newer:

```
cd companion
powershell -ExecutionPolicy Bypass -File build.ps1
```

It writes `dist\DeskpanelCompanion.exe` (about 17 MB), and runs the new file's own check before it says
`built and checked`. Copy the `.exe` to a folder on the PC's own disk and start it. Keep it off network drives:
Windows asks before it runs a program from one, and the drive may not be there yet when you sign in.

**From source.** Windows, Python 3.12 or newer.

```
cd companion
pip install -r requirements.txt
pythonw companion.py
```

`pythonw` runs it with no console window.

Either way an icon (a "D") appears in the tray; if you don't see it, look behind the `^` arrow. Starting it
twice does nothing: one copy runs.

**Start with Windows.** Tray menu → **Start with Windows**. A tick means Windows starts this copy when you sign
in. It is one entry under your own account's `Run` key: no admin rights, no service, and unticking removes it.
If you move the `.exe`, or change between the `.exe` and the source, the tick goes away: tick it again and the
entry points at the copy you are running.

## Settings

The first run creates `%APPDATA%\Deskpanel\companion.json`. Tray menu → **Open settings file**, edit, save,
then **Reload settings**.

| Setting | What it is |
|---------|------------|
| `server` | your Deskpanel server, `http://<server-ip>:8088` |
| `token` | the `COMPANION_TOKEN` from the server's `aggregator/.env`. Empty = buttons off |
| `actions` | what the panel's buttons can do: see [Actions](#actions) |
| `wow.enabled` | `true` turns the WoW bridge on. Off unless you set it |
| `wow.token` | the `WOW_TOKEN` from the server's `aggregator/.env` |
| `wow.window_title` | the game window's title |
| `wow.auctionator_path` | Auctionator's saved file, with `/` in the path. Empty = no prices |
| `wow.auctionator_db_key` | the realm and faction key in that file, for example `PvE Horde` |
| `wow.prices_override` | a file of your own prices in the same folder as the settings, `{"itemID": copper}` |

Each character's session clock (`session.json`), the item names the addon has sent (`names.json`) and the log
(`companion.log`) live in the same folder.

**The panel's messages are in the log too.** Whatever lands on the panel's bell (a service down or back, the
radar moving to another source, a note from a script) is written to `companion.log` as a `message` line within
half a minute, with the time it was raised: `WARNING message: 17:40 Weather: Radar: Iowa State isn't answering.
Now from NOAA MRMS.` Each message is logged once (`messages_seen.txt` remembers the last one), and the ones raised
while the app wasn't running arrive when it starts, as far back as the server keeps them (the last 20). It
needs an aggregator that sends them; an older one sends none and nothing else changes.

## Actions

Each entry in `actions` has an `id` (lower-case letters, digits, `-`, `_`, `.`; a button card names it), a `name`
(what the editor lists) and a `type`:

| Type | Settings | Does |
|------|----------|------|
| `launch` | `path`, optional `args` (a list) and `cwd` | starts that program. No shell: the path is run as written, the arguments are passed untouched |
| `open` | `target` | opens one shortcut (`.lnk`), file or link, as a double-click would. This is how Steam (`steam://rungameid/<id>`), Epic and Store apps start |
| `folder` | `path` | opens the folder in Explorer |
| `media` | `command`: `play_pause`, `next`, `previous` or `stop` | controls whatever is playing. `play_pause` shows the track's title on its button |
| `mic_mute` | none | mutes or unmutes the default microphone. Its button lights while muted |

`%NAMES%` in a path are expanded (`%USERPROFILE%\\Downloads`). In JSON a backslash is written twice, or use `/`.

```json
"actions": [
  {"id": "obs", "name": "OBS", "type": "launch", "path": "C:/Program Files/obs-studio/bin/64bit/obs64.exe"},
  {"id": "game", "name": "Play", "type": "open", "target": "steam://rungameid/000000"},
  {"id": "downloads", "name": "Downloads", "type": "folder", "path": "%USERPROFILE%/Downloads"},
  {"id": "play", "name": "Play / pause", "type": "media", "command": "play_pause"},
  {"id": "next", "name": "Next track", "type": "media", "command": "next"},
  {"id": "mic", "name": "Mic", "type": "mic_mute"}
]
```

On the panel, a button card names one: `{"id": "b-mic", "type": "button", "at": [1, 1], "size": "1x1", "title": "Mic",
"value": {"action": "mic"}}` (see [the layout](../docs/layout.md)). A press that the PC doesn't collect within
8 seconds is dropped: nothing ever runs late.

An entry with a mistake is skipped and named in the log; the others still work.

### On the panel

![The button cards](../docs/screenshots/buttons.png)

Add buttons in the screen editor: the **button** card lists the actions this PC offers, so you pick one and,
if you like, another icon. On the panel:

- **Tap** runs the action. A button with a state (mic, play/pause) lights up while it is on and shows its text
  (`muted`, the track's title); the others flash their title when the PC has done it.
- **Dim** means the PC's Companion isn't running (`PC offline`) or has no action by that id. A tap says which.
- A red message says what went wrong: `The PC didn't answer`, `The PC couldn't do that` (the reason is in
  `companion.log`).

## The tray menu

| Line | Means |
|------|-------|
| `Server: host:port (connected)` | the line to the server is up: buttons work |
| `Server: ... (can't reach the server)` | it retries every 5 seconds. `not set`: fill in `server` |
| `Server: ... (refused (check token))` | `token` isn't the server's `COMPANION_TOKEN` |
| `Server: ... (buttons off: no token)` | `token` is empty: only the WoW bridge runs |
| `Actions: 6` | how many actions loaded; `2 skipped (see log)` names entries with mistakes |
| `settings: error (see log)` | the settings file doesn't parse; **Open log** says where. Nothing runs until it's fixed and reloaded |
| `WoW bridge: off` | `wow.enabled` is false |
| `WoW bridge: reading` | frames are decoding and reaching the server |
| `WoW bridge: no game window` | no window with that title, it is minimised, or it is too narrow |
| `WoW bridge: strip not found` | the window is there but the strip isn't decoding: `/dpl show`, something covering the corner, or the addon and the Companion are on different protocol versions |
| `WoW bridge: can't reach the server` | reading, but posting fails: check `server` and `wow.token` |

Under those lines: **Start with Windows** ([above](#install-and-run)), **Open settings file**, **Open log**,
**Reload settings** (after you edit the file) and **Quit**.

## When it looks wrong

`python companion.py --debug` runs it in a console and logs every decoded frame and a good/bad count every 10 s.
Quit the tray copy first: only one runs at a time.

The `.exe` has no console; it writes the same `companion.log`. `DeskpanelCompanion.exe --selftest report.txt`
loads everything the app can come to need and writes `ok`, or what failed, to that file. It doesn't start the
app, so it runs beside a copy that is in use.

## Tests

In `companion/`: `python test_protocol.py`, `test_session.py`, `test_settings.py`, `test_bridge.py`,
`test_actions.py`, `test_autostart.py`, `test_channel.py`, `test_companion.py`. Each prints `ok`.

The WoW addon has a check of its own, from the repository's top folder: `python3 wow/addon/test_frame.py` runs the
addon outside the game (Lua 5.1 from a Docker container, against a pretend game client) and decodes the strip it
draws with this folder's parser. It prints `ok` too.

Designed with Claude (Anthropic), built with Claude Code.
