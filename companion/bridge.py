"""Deskpanel WoW bridge: reads the DeskpanelLink strip off the screen and decodes it.

Display only. It captures a thin strip at the top-left corner of the game window, works out session figures and posts them
to the Deskpanel aggregator. Nothing else: no input to the
game, no memory reading, no automation.

The Companion (companion.py) runs it on a thread when "wow" is enabled in its settings.
"""
import ctypes
import json
import logging
import os
import threading
import time
import urllib.request
from ctypes import wintypes

import mss

import protocol
from prices import Prices
from session import Session, document

GRAB_W, GRAB_H = protocol.NBLOCKS * protocol.MAX_BLOCK, protocol.MAX_BLOCK
user32 = ctypes.windll.user32
log = logging.getLogger("bridge")


def strip_region(title: str) -> dict | None:
    """Screen rectangle of the game window's top-left corner; None when the window is missing or minimised."""
    hwnd = user32.FindWindowW(None, title)
    if not hwnd or user32.IsIconic(hwnd):
        return None
    rect, origin = wintypes.RECT(), wintypes.POINT(0, 0)
    user32.GetClientRect(hwnd, ctypes.byref(rect))
    user32.ClientToScreen(hwnd, ctypes.byref(origin))
    if rect.right < protocol.NBLOCKS * protocol.MIN_BLOCK or rect.bottom < GRAB_H:
        return None
    return {"left": origin.x, "top": origin.y, "width": min(GRAB_W, rect.right), "height": GRAB_H}


def capture(sct, region: dict) -> dict | None:
    """One decoded frame from the screen, or None."""
    shot = sct.grab(region)
    raw, w = shot.raw, shot.width  # BGRA

    def px(x, y):
        i = (y * w + x) * 4
        return raw[i + 2], raw[i + 1], raw[i]
    frame = protocol.read_strip(px, shot.width, shot.height)
    # ponytail: if CRC errors persist with good sync (colour management), a fewer-bits-per-channel
    # protocol version gets chosen here. Not built until that happens.
    return protocol.parse(frame) if frame else None


def post(server: str, token: str, doc: dict) -> str | None:
    """Send the document to the aggregator; returns what went wrong, or None."""
    req = urllib.request.Request(server.rstrip("/") + "/api/v1/wow", json.dumps(doc).encode(), method="POST",
                                 headers={"Authorization": "Bearer " + token, "Content-Type": "application/json"})
    try:
        # ponytail: sent from the capture loop, so a server that hangs costs up to 2 s of frames. A thread if it matters.
        urllib.request.urlopen(req, timeout=2).close()
    except OSError as e:  # URLError and HTTPError are OSErrors
        return str(e)
    return None


def status_text(has_region: bool, since_good: float, post_error: str | None) -> str:
    """What the tray says about the bridge. since_good: seconds since the last frame that decoded."""
    if not has_region:
        return "no game window"
    if since_good >= 2:
        return "strip not found"
    return "can't reach the server" if post_error else "reading"


class Bridge:
    """cfg is settings.wow()'s dict. session.json, names.json and the prices override live in data_dir."""

    def __init__(self, cfg: dict, data_dir: str):
        self.title = cfg.get("window_title", "World of Warcraft")
        self.server, self.token = cfg["server"], cfg.get("token", "")
        self.prices = None
        if cfg.get("auctionator_path"):
            override = cfg.get("prices_override")
            self.prices = Prices(cfg["auctionator_path"], cfg.get("auctionator_db_key", "PvE Horde"),
                                 os.path.join(data_dir, override) if override else None)
        self.session = Session(os.path.join(data_dir, "session.json"))
        self.names_path, self.names = os.path.join(data_dir, "names.json"), {}  # item names the addon has sent
        if os.path.exists(self.names_path):
            try:
                with open(self.names_path, encoding="utf-8") as f:
                    self.names = json.load(f)
            except (OSError, ValueError):
                pass
        self._status = (False, float("inf"), None)  # status_text's arguments, as of the loop's last look

    def status(self) -> str:
        return status_text(*self._status)  # one tuple, swapped whole: safe from another thread

    def run(self, stop: threading.Event) -> None:
        try:
            ctypes.windll.shcore.SetProcessDpiAwareness(2)  # real pixels, not scaled ones
        except OSError:
            pass  # already set for this process (a reload)
        good = bad = posts = 0
        post_error = None
        state = last_shown = None
        last_good = last_post = last_prices = 0.0
        last_report = time.monotonic()
        failure = None
        with mss.MSS() as sct:
            while not stop.is_set():
              try:  # (the body keeps its indentation: one bad tick must not end the bridge)
                tick, now = time.monotonic(), time.time()
                region = strip_region(self.title)
                frame = capture(sct, region) if region else None
                if frame:
                    good += 1
                    state, last_good = frame, now
                    self.session.frame(frame, now)
                    if frame["name"] and self.names.get(str(frame["name"][0])) != frame["name"][1]:
                        self.names[str(frame["name"][0])] = frame["name"][1]
                        with open(self.names_path, "w", encoding="utf-8") as f:
                            json.dump(self.names, f)
                    shown = {k: v for k, v in frame.items() if k not in ("seq", "name", "prof")}  # (the slots take turns)
                    if shown != last_shown:
                        log.debug("%s", shown)
                    last_shown = shown
                else:
                    bad += 1
                # Before the post, which can block for its 2 s timeout: the age is as of this look, not of the asking.
                self._status = (region is not None, now - last_good, post_error)
                # Post twice a second, and only while the game is sending: silence is how the panel knows it's offline.
                if state and now - last_good < 2 and now - last_post >= 0.5:
                    last_post = now
                    if self.prices and now - last_prices >= 5:
                        last_prices = now
                        self.prices.refresh()
                    error = post(self.server, self.token, document(state, self.session, self.prices, self.names, now))
                    if error and not post_error:
                        log.warning("post failed: %s", error)
                    elif post_error and not error:
                        log.info("posting again")
                    post_error = error
                    posts += error is None
                self._status = (region is not None, now - last_good, post_error)
                failure = None
                if tick - last_report >= 10:
                    log.debug("%d good, %d bad, %d posted in the last %.0f s%s", good, bad, posts, tick - last_report,
                              "" if region else " (no game window)")
                    good = bad = posts = 0
                    last_report = tick
                stop.wait(max(0.0, 0.1 - (time.monotonic() - tick)))
              except Exception as e:  # a capture refused (lock screen), a file that won't write: try again
                if repr(e) != failure:
                    failure = repr(e)
                    log.exception("a tick failed; carrying on")
                self._status = (False, float("inf"), None)
                stop.wait(1)
