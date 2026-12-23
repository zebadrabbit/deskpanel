"""What a button on the panel can do on this PC. A press names an action by its id; everything an action does is
set here, in the settings' "actions" list, never by the server.

No action sends input: nothing here synthesises a key or a mouse event. Media control goes through Windows'
media-session API, the microphone through Core Audio. Nothing takes a shell command either: launch starts one
executable with a list of arguments, open and folder open one target the way a double-click does.

Adding a type (OBS next): a subclass of Action with `type`, `__init__(entry)` that raises ValueError on bad
settings, `run()`, and `state()` if it has one; then a line in TYPES.
"""
import asyncio
import contextlib
import ctypes
import os
import re
import subprocess
import sys

ID_RE = re.compile(r"^[a-z0-9][a-z0-9_.-]{0,39}$")  # the aggregator's actionIDRe


class ActionError(Exception):
    """An action that could not run; its text reaches the panel."""


class Action:
    type = ""
    stateful = False
    icon = "launch"  # the picture the panel's button gets unless its card names another

    def __init__(self, entry: dict):
        self.id = entry["id"]
        self.name = str(entry.get("name") or self.id)[:40]

    def run(self) -> None:
        raise NotImplementedError

    def state(self) -> dict | None:
        """{"on": bool, "text": str}, or None when there is nothing to say (or no state at all)."""
        return None


@contextlib.contextmanager
def _outside():
    """For the moment of starting something. As an .exe the app runs from an unpacked folder that Windows searches
    for DLLs before its own, and a program started from it would inherit that search, and could load this app's
    copies of common DLLs. Lift it, start the program, put it back. From source there is nothing to lift."""
    home = getattr(sys, "_MEIPASS", None)
    if home:
        ctypes.windll.kernel32.SetDllDirectoryW(None)
    try:
        yield
    finally:
        if home:
            ctypes.windll.kernel32.SetDllDirectoryW(home)


def _text(entry: dict, key: str) -> str:
    v = entry.get(key)
    if not isinstance(v, str) or not v.strip():
        raise ValueError(f'needs "{key}"')
    return os.path.expandvars(v)


class Launch(Action):
    type = "launch"

    def __init__(self, entry):
        super().__init__(entry)
        self.path = _text(entry, "path")
        self.args = entry.get("args", [])
        if not isinstance(self.args, list) or not all(isinstance(a, str) for a in self.args):
            raise ValueError('"args" is a list of texts')
        self.cwd = os.path.expandvars(entry["cwd"]) if isinstance(entry.get("cwd"), str) else None

    def run(self):
        try:  # a list and no shell: the path is run as it is, the arguments are never parsed
            with _outside():
                subprocess.Popen([self.path, *self.args], cwd=self.cwd or os.path.dirname(self.path) or None,
                                 shell=False, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL,
                                 creationflags=subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP)
        except OSError as e:
            raise ActionError(e.strerror or str(e)) from e


class Open(Action):
    """One shortcut, file or link (steam://..., a Store app's URI), opened as a double-click would."""
    type = "open"

    def __init__(self, entry):
        super().__init__(entry)
        self.target = _text(entry, "target")

    def run(self):
        try:
            with _outside():
                os.startfile(self.target)
        except OSError as e:
            raise ActionError(e.strerror or str(e)) from e


class Folder(Action):
    type = "folder"
    icon = "folder"

    def __init__(self, entry):
        super().__init__(entry)
        self.path = _text(entry, "path")

    def run(self):
        if not os.path.isdir(self.path):
            raise ActionError("no such folder")
        with _outside():
            os.startfile(self.path)


class Media(Action):
    """Windows' media session: what the volume flyout's buttons talk to. Not media keys."""
    type = "media"
    COMMANDS = {"play_pause": "try_toggle_play_pause_async", "next": "try_skip_next_async",
                "previous": "try_skip_previous_async", "stop": "try_stop_async"}

    def __init__(self, entry):
        super().__init__(entry)
        self.command = entry.get("command")
        if not isinstance(self.command, str) or self.command not in self.COMMANDS:
            raise ValueError('"command" is one of ' + ", ".join(self.COMMANDS))
        self.stateful = self.command == "play_pause"
        self.icon = "play" if self.stateful else self.command

    @staticmethod
    async def _session():
        from winrt.windows.media.control import GlobalSystemMediaTransportControlsSessionManager as Manager
        return (await Manager.request_async()).get_current_session()

    def run(self):
        async def go():
            session = await self._session()
            if not session:
                raise ActionError("nothing is playing")
            if not await getattr(session, self.COMMANDS[self.command])():
                raise ActionError("the player refused")
        try:
            asyncio.run(go())
        except OSError as e:
            raise ActionError(str(e)) from e

    def state(self):
        if not self.stateful:
            return None

        async def go():
            from winrt.windows.media.control import GlobalSystemMediaTransportControlsSessionPlaybackStatus as Status
            session = await self._session()
            if not session:
                return {"on": False, "text": ""}
            info = await session.try_get_media_properties_async()
            return {"on": session.get_playback_info().playback_status == Status.PLAYING, "text": info.title or ""}
        try:
            return asyncio.run(go())
        except OSError:
            return None


class MicMute(Action):
    """Mute on the default recording device, through Core Audio. on = muted."""
    type = "mic_mute"
    stateful = True
    icon = "mute"

    @staticmethod
    def _volume():
        from comtypes import CLSCTX_ALL
        from pycaw.pycaw import AudioUtilities, IAudioEndpointVolume
        mic = AudioUtilities.GetMicrophone()
        if mic is None:
            raise ActionError("no microphone")
        if hasattr(mic, "EndpointVolume"):  # newer pycaw wraps the device
            return mic.EndpointVolume
        return mic.Activate(IAudioEndpointVolume._iid_, CLSCTX_ALL, None).QueryInterface(IAudioEndpointVolume)

    def run(self):
        try:
            volume = self._volume()
            volume.SetMute(0 if volume.GetMute() else 1, None)
        except OSError as e:  # COMError is an OSError
            raise ActionError("no microphone") from e

    def state(self):
        try:
            muted = bool(self._volume().GetMute())
        except (OSError, ActionError):
            return None
        return {"on": muted, "text": "muted" if muted else "live"}


TYPES = {cls.type: cls for cls in (Launch, Open, Folder, Media, MicMute)}


def load(entries) -> tuple[dict[str, Action], list[str]]:
    """The settings' actions by id, and what's wrong with each entry that was skipped."""
    acts, problems = {}, []
    for n, entry in enumerate(entries if isinstance(entries, list) else [], 1):
        where = f"action {n}"
        try:
            if not isinstance(entry, dict):
                raise ValueError("not an object")
            where = f"action {n} ({entry.get('id')!r})"
            if not isinstance(entry.get("id"), str) or not ID_RE.match(entry["id"]):
                raise ValueError('"id" is a-z, 0-9, - _ . (at most 40)')
            if entry["id"] in acts:
                raise ValueError("that id is already used")
            if not isinstance(entry.get("type"), str) or entry["type"] not in TYPES:
                raise ValueError('"type" is one of ' + ", ".join(TYPES))
            acts[entry["id"]] = TYPES[entry["type"]](entry)
        except ValueError as e:
            problems.append(f"{where}: {e}")
    return acts, problems


def catalogue(acts: dict[str, Action]) -> list[dict]:
    """The actions as the aggregator's sync takes them: ids and names only, never what they run."""
    return [{"id": a.id, "name": a.name, "type": a.type, "stateful": a.stateful, "icon": a.icon}
            for a in acts.values()]
