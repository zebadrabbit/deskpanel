"""Runs the addon outside the game and decodes what its strip shows with the Companion's own parser.

Run: python3 wow/addon/test_frame.py   (plain asserts; needs Docker, where Lua 5.1 comes from)
test_frame.lua is the pretend game client; this file reads the frames it prints.
"""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(here, "..", "..", "companion"))
import protocol as p  # noqa: E402
from session import Session  # noqa: E402

run = subprocess.run(["docker", "run", "--rm", "-v", here + ":/a:ro", "alpine:3", "sh", "-c",
                      "apk add --no-cache lua5.1 >/dev/null 2>&1 && luac5.1 -p /a/DeskpanelLink/DeskpanelLink.lua && "
                      "lua5.1 /a/test_frame.lua /a/DeskpanelLink/DeskpanelLink.lua && "
                      "lua5.1 /a/test_frame.lua /a/DeskpanelLink/DeskpanelLink.lua hidden"], capture_output=True, text=True)
assert run.returncode == 0, run.stdout[-2000:] + run.stderr[-2000:]


def decode(blocks: bytes) -> dict:
    """The strip as the bridge sees it on screen, at 4 pixels a block."""
    def px(x, y):
        i = x // 4 * 3
        return tuple(blocks[i:i + 3]) if i + 3 <= len(blocks) else (0, 0, 0)
    frame = p.read_strip(px, 2000, 16)
    assert frame, "no strip found"
    state = p.parse(frame)
    assert state, "the frame doesn't decode"
    return state


steps, session, now, step = {}, Session(), 1000.0, None
for line in run.stdout.splitlines():
    kind, _, rest = line.partition(" ")
    if kind == "STEP":
        step = rest
    elif kind == "FRAME":
        now += 0.1
        state = decode(bytes.fromhex(rest))
        session.frame(state, now)
        steps[step] = (state, session.professions())  # as each step ends


def prof(name, rank, top, bonus=0, gained=0):
    return {"name": name, "rank": rank, "max": top, "bonus": bonus, "gained": gained}


ALL = [prof("Skinning", 241, 300), prof("Leatherworking", 212, 225, 15), prof("Fishing", 150, 150, 75),
       prof("Cooking", 178, 225), prof("First Aid", 95, 150)]
state, profs = steps["calm"]
for key, want in {"level": 48, "xp": 11061, "xp_max": 135100, "rested": 9226, "money": 670237, "bag_free": 4, "bag_total": 16,
                  "combat": False, "mounted": True, "mail": True, "durability": 81, "ammo": 1432, "zone": "Badlands",
                  "subzone": "The Dustbowl", "items": [{"id": 4304, "bag": 46, "looted": 0}], "name": (4304, "Thick Leather"),
                  "stats": {"strength": 53, "agility": 80, "stamina": 61, "intellect": 30, "spirit": 41, "attack_power": 440,
                            "crit": 3.3, "armor": 1210}, "prof_count": 5}.items():
    assert state[key] == want, (key, state[key])
assert profs == ALL, profs
# In a fight the client hides figures from addons: the last readable ones stay, and so does the list.
for name in ("numbers hidden", "all hidden"):
    state, profs = steps[name]
    assert state["combat"] and state["prof_count"] == 5 and profs == ALL, (name, state["prof_count"], profs)
    assert state["stats"]["agility"] == 80
state, profs = steps["skill up"]
assert profs == [prof("Skinning", 242, 300, gained=1)] + ALL[1:], profs
state, profs = steps["dropped"]
assert state["prof_count"] == 4 and [x["name"] for x in profs] == ["Skinning", "Leatherworking", "Fishing", "First Aid"], profs
state, profs = steps["none"]
assert state["prof_count"] == 0 and state["prof"] is None and profs == []
# Logged in during a fight: a level never read is not sent as 0 (the bridge would count the whole level as gained).
state, profs = steps["hidden start"]
assert state["combat"] and state["prof_count"] == 0 and profs == [], (state["prof_count"], profs)
state, profs = steps["revealed"]
assert profs == ALL, profs
print("ok")
