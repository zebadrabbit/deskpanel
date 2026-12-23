"""Deskpanel Companion: the tray app on the PC. It runs the actions the panel's buttons name (actions.py,
channel.py) and hosts the WoW bridge (bridge.py) when "wow" is enabled.

It never sends input to anything: no keystrokes, no mouse. See README.md.

Usage: pythonw companion.py   (python companion.py --debug to watch it in a console)
Built as one file by build.ps1: DeskpanelCompanion.exe, which needs no Python.
"""
import argparse
import ctypes
import logging
import logging.handlers
import os
import sys
import threading
import traceback
from urllib.parse import urlsplit

import settings

log = logging.getLogger("companion")


class App:
    """What runs behind the tray: the settings, the line to the server and, when enabled, the WoW bridge."""

    def __init__(self, settings_path: str, bridge_cls=None, channel_cls=None):
        self.settings_path = settings_path
        self.bridge_cls, self.channel_cls = bridge_cls, channel_cls
        self.cfg, self.error = {}, None
        self.bridge = self.channel = None
        self.acts, self.skipped = {}, 0
        self.workers = []             # (name, thread, its stop event)
        self.lock = threading.Lock()  # reload from the tray's thread, stop from the main one

    def start(self) -> None:
        with self.lock:
            self._start()

    def reload(self) -> None:
        """Stop everything, read the settings again, start what they ask for. Never two of anything at once."""
        with self.lock:
            if self._stop():
                self._start()

    def stop(self) -> None:
        with self.lock:
            self._stop()

    def status_lines(self) -> list[str]:
        if self.error:
            lines = ["settings: error (see log)"]
        else:
            host = urlsplit(self.cfg.get("server", "")).netloc
            if not host or "<" in host:
                lines = ["Server: not set"]
            else:
                channel = self.channel
                lines = [f"Server: {host} ({channel.status() if channel else 'buttons off: no token'})"]
        if self.acts or self.skipped:
            lines.append(f"Actions: {len(self.acts)}" + (f", {self.skipped} skipped (see log)" if self.skipped else ""))
        bridge = self.bridge
        return lines + ["WoW bridge: " + (bridge.status() if bridge else "off")]

    def _start(self) -> None:
        self.cfg, self.error = settings.load(self.settings_path)
        self.acts, self.skipped = {}, 0
        if self.error:
            log.error("settings: %s", self.error)
            return
        import actions
        self.acts, problems = actions.load(self.cfg.get("actions", []))
        self.skipped = len(problems)
        for problem in problems:
            log.warning("settings: %s: skipped", problem)
        host = urlsplit(self.cfg.get("server", "")).netloc
        if host and "<" not in host and self.cfg.get("token"):
            if self.channel_cls is None:
                from channel import Channel
                self.channel_cls = Channel
            self.channel = self.channel_cls(self.cfg["server"], self.cfg["token"], self.acts,
                                            os.path.join(os.path.dirname(os.path.abspath(self.settings_path)), "messages_seen.txt"))
            self._spawn("channel", self.channel)
        wow = settings.wow(self.cfg)
        if not wow:
            log.info("WoW bridge: off")
            return
        if self.bridge_cls is None:
            from bridge import Bridge  # here, so a PC that never turns it on never loads the capture code
            self.bridge_cls = Bridge
        try:
            self.bridge = self.bridge_cls(wow, os.path.dirname(os.path.abspath(self.settings_path)))
        except Exception as e:  # a wrong path or value in the settings
            self.error = f"WoW bridge: {e}"
            log.exception("WoW bridge: not started")
            return
        self._spawn("WoW bridge", self.bridge)
        log.info("WoW bridge: on")

    def _spawn(self, name: str, worker) -> None:
        stop = threading.Event()
        thread = threading.Thread(target=self._run, args=(name, worker, stop), daemon=True)
        self.workers.append((name, thread, stop))
        thread.start()

    @staticmethod
    def _run(name, worker, stop) -> None:
        try:
            worker.run(stop)
        except Exception:
            log.exception("%s: stopped by an error", name)

    def _stop(self) -> bool:
        """False when something is still on its way out (stuck in a post): reload again in a moment."""
        for _, _, stop in self.workers:
            stop.set()
        for name, thread, _ in self.workers:
            thread.join(5)
            if thread.is_alive():
                log.error("%s: didn't stop in 5 s; not starting another yet", name)
                return False
        self.workers = []
        self.bridge = self.channel = None
        return True


def selftest(report: str) -> int:
    """Load everything the app can come to need, the way a first run on a fresh PC would, and write how it went to
    `report`: "ok", or what failed. build.ps1 runs this on each new .exe, so a build that left a module out fails
    there and not on a desk. It uses a settings folder of its own, reads the player's and the microphone's state,
    and runs no action."""
    try:
        import tempfile
        import actions
        import autostart
        import bridge   # noqa: F401  (the screen capture)
        import channel  # noqa: F401
        import tray     # noqa: F401  (the tray icon and the picture library)
        cfg, error = settings.load(os.path.join(tempfile.mkdtemp(), "companion.json"))  # from the example inside
        acts, problems = actions.load([{"id": "play", "type": "media", "command": "play_pause"},
                                       {"id": "mic", "type": "mic_mute"}])
        if error or problems or "actions" not in cfg:
            raise RuntimeError(error or problems or "the example settings are not the ones expected")
        for act in acts.values():
            act.state()  # Windows' media session and Core Audio: both load their libraries on first use
        autostart.command()
        text = "ok"
    except Exception:
        text = traceback.format_exc()
    with open(report, "w", encoding="utf-8") as f:
        f.write(text)
    return 0 if text == "ok" else 1


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--debug", action="store_true", help="log more, and to the console too")
    ap.add_argument("--settings", default=settings.PATH, help="settings file (default: %(default)s)")
    ap.add_argument("--selftest", metavar="FILE", help="load everything, write how it went to FILE, and exit")
    args = ap.parse_args()
    if args.selftest:  # before the one-copy check: it must run beside a copy that is in use
        sys.exit(selftest(args.selftest))

    mutex = ctypes.windll.kernel32.CreateMutexW(None, False, "DeskpanelCompanion")  # held until the process ends
    if ctypes.windll.kernel32.GetLastError() == 183:  # ERROR_ALREADY_EXISTS: one copy is enough
        return

    data_dir = os.path.dirname(os.path.abspath(args.settings))
    os.makedirs(data_dir, exist_ok=True)
    log_path = os.path.join(data_dir, "companion.log")
    handlers = [logging.handlers.RotatingFileHandler(log_path, maxBytes=1_000_000, backupCount=2, encoding="utf-8")]
    if args.debug and sys.stderr:
        handlers.append(logging.StreamHandler())
    logging.basicConfig(level=logging.DEBUG if args.debug else logging.INFO, handlers=handlers,
                        format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    logging.getLogger("PIL").setLevel(logging.INFO)

    import tray  # after the mutex: a second copy never loads the tray
    app = App(args.settings)
    log.info("started")
    app.start()
    try:
        tray.run(app.status_lines, app.reload, args.settings, log_path)
    finally:
        app.stop()
        log.info("stopped")
    del mutex


if __name__ == "__main__":
    main()
