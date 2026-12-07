"""Deskpanel WoW bridge: reads the DeskpanelLink strip off the screen and decodes it.

Display only. It captures a thin strip at the top-left corner of the game window, works out session figures and posts them
to the Deskpanel aggregator. Nothing else: no input to the
game, no memory reading, no automation.

Usage: python bridge.py [--debug] [--config config.json]
"""
import argparse
import ctypes
import json
import os
import sys
import time
import urllib.request
from ctypes import wintypes

import mss

import protocol
from prices import Prices
from session import Session, document

GRAB_W, GRAB_H = protocol.NBLOCKS * protocol.MAX_BLOCK, protocol.MAX_BLOCK
user32 = ctypes.windll.user32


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


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--debug", action="store_true", help="print each new frame and a running good/bad count")
    ap.add_argument("--config", default=os.path.join(here, "config.json"), help="settings file (see config.example.json)")
    args = ap.parse_args()
    cfg = {}
    if os.path.exists(args.config):
        with open(args.config, encoding="utf-8") as f:
            cfg = json.load(f)
    elif not args.debug:
        sys.exit(f"no settings file at {args.config}: copy config.example.json to config.json and fill it in")
    title = cfg.get("window_title", "World of Warcraft")
    server, token = cfg.get("server"), cfg.get("token", "")
    base = os.path.dirname(os.path.abspath(args.config))
    prices = None
    if cfg.get("auctionator_path"):
        override = cfg.get("prices_override")
        prices = Prices(cfg["auctionator_path"], cfg.get("auctionator_db_key", "PvE Horde"),
                        os.path.join(base, override) if override else None)
    session = Session(os.path.join(base, "session.json"))
    names_path, names = os.path.join(base, "names.json"), {}  # item names the addon has sent, kept between runs
    if os.path.exists(names_path):
        try:
            with open(names_path, encoding="utf-8") as f:
                names = json.load(f)
        except (OSError, ValueError):
            pass
    ctypes.windll.shcore.SetProcessDpiAwareness(2)  # real pixels, not scaled ones

    good = bad = posts = 0
    post_error = None
    state = last_shown = None
    last_good = last_post = last_prices = 0.0
    last_report = time.monotonic()
    with mss.MSS() as sct:
        while True:
            tick, now = time.monotonic(), time.time()
            region = strip_region(title)
            frame = capture(sct, region) if region else None
            if frame:
                good += 1
                state, last_good = frame, now
                session.frame(frame, now)
                if frame["name"] and names.get(str(frame["name"][0])) != frame["name"][1]:
                    names[str(frame["name"][0])] = frame["name"][1]
                    with open(names_path, "w", encoding="utf-8") as f:
                        json.dump(names, f)
                shown = {k: v for k, v in frame.items() if k not in ("seq", "name")}
                if args.debug and shown != last_shown:
                    print(shown, flush=True)
                last_shown = shown
            else:
                bad += 1
            # Post twice a second, and only while the game is sending: silence is how the panel knows it's offline.
            if server and state and now - last_good < 2 and now - last_post >= 0.5:
                last_post = now
                if prices and now - last_prices >= 5:
                    last_prices = now
                    prices.refresh()
                post_error = post(server, token, document(state, session, prices, names, now))
                posts += post_error is None
            if args.debug and tick - last_report >= 10:
                print(f"-- {good} good, {bad} bad, {posts} posted in the last {tick - last_report:.0f} s"
                      f"{'' if region else ' (no game window)'}{' post failed: ' + post_error if post_error else ''}",
                      flush=True)
                good = bad = posts = 0
                last_report = tick
            time.sleep(max(0.0, 0.1 - (time.monotonic() - tick)))


if __name__ == "__main__":
    main()
