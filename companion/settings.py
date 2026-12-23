"""The Companion's settings file: %APPDATA%\\Deskpanel\\companion.json, made from the example on first run."""
import json
import os
import shutil
import sys

DATA_DIR = os.path.join(os.environ.get("APPDATA", os.path.expanduser("~")), "Deskpanel")
PATH = os.path.join(DATA_DIR, "companion.json")
_EXAMPLE = os.path.join(getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__))), "companion.example.json")


def load(path: str | None = None) -> tuple[dict, str | None]:
    """The settings and what's wrong with them (None when fine). A missing file is created from the example;
    one that doesn't parse is left alone and reads as no settings."""
    path = path or PATH
    try:
        if not os.path.exists(path):
            os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
            shutil.copyfile(_EXAMPLE, path)
        with open(path, encoding="utf-8") as f:
            cfg = json.load(f)
        if not isinstance(cfg, dict):
            return {}, f"{path}: not a JSON object"
        return cfg, None
    except (OSError, ValueError) as e:
        return {}, f"{path}: {e}"


def wow(cfg: dict) -> dict | None:
    """The WoW bridge's settings with the server copied in, or None while it is switched off."""
    block = cfg.get("wow")
    if not isinstance(block, dict) or not block.get("enabled") or not cfg.get("server"):
        return None
    return {**block, "server": cfg["server"]}
