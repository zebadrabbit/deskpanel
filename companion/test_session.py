"""Run: python test_session.py  (plain asserts)"""
import json
import os
import tempfile

import prices as pr
from session import Session, document

STATE = {"session": 3, "money": 100_000, "level": 48, "zone": "Tanaris", "subzone": "Gadgetzan", "combat": False,
         "dead": False, "resting": False, "mounted": False, "flying": False, "sticky": True, "mail": True, "dps": 150, "damage": 2394, "ammo": None, "stats": {"strength": 53}, "xp": 1, "xp_max": 2, "rested": 0, "bag_free": 4,
         "bag_total": 56, "durability": 89, "items": [{"id": 999, "bag": 2, "looted": 2}, {"id": 4304, "bag": 46, "looted": 10},
                   {"id": 4291, "bag": 3, "looted": 0}]}

tmp = tempfile.mkdtemp()
path = os.path.join(tmp, "session.json")

# the clock: frames 1 s apart count; a gap of 30 s or more does not
s = Session(path)
s.frame(STATE, 1000.0)
assert s.snapshot(STATE, 1000.0) == {"seconds": 0, "paused": False, "gold": 0, "gold_per_hour": None}
for t in range(1001, 1121):
    s.frame(dict(STATE, money=100_000 + (t - 1000) * 10), float(t))
assert s.elapsed == 120
snap = s.snapshot(dict(STATE, money=101_200), 1120.0)
assert snap == {"seconds": 120, "paused": False, "gold": 1200, "gold_per_hour": 36000}
assert not s.paused(1149.0) and s.paused(1150.0)        # 30 s without a frame pauses
s.frame(STATE, 1500.0)                                   # back after a long gap: the gap isn't counted
assert s.elapsed == 120 and not s.paused(1500.0)

# a bridge restart carries on; /dpl reset (a new session number) starts over from the current money
s.frame(STATE, 1511.0)                                   # 11 s later: counted and saved
again = Session(path)
again.frame(STATE, 1600.0)
assert (again.number, again.start_money, again.elapsed) == (3, 100_000, 131.0)

# another character has its own clock and purse; coming back picks the first one's session up again
DRUID = dict(STATE, char=77, session=0, money=5_000)
again.frame(DRUID, 1700.0)
again.frame(dict(DRUID, money=5_400), 1710.0)
assert again.snapshot(dict(DRUID, money=5_400), 1710.0)["gold"] == 400 and again.elapsed == 10
again.frame(dict(STATE, money=100_700), 1720.0)          # 10 s after the druid's last frame: not this one's play
assert again.snapshot(dict(STATE, money=100_700), 1720.0)["gold"] == 700 and again.elapsed == 131.0
again.frame(DRUID, 1730.0)                               # (saves: more than 10 s since the druid's own last save)
assert Session(path).chars == {"0": {"number": 3, "start_money": 100_000, "elapsed": 131.0, "fights": [], "prof_start": {}},
                               "77": {"number": 0, "start_money": 5_000, "elapsed": 10.0, "fights": [], "prof_start": {}}}

again.frame(dict(STATE, session=4, money=250_000), 2000.0)
assert again.snapshot(dict(STATE, session=4, money=250_500), 2000.0)["gold"] == 500 and again.elapsed == 0
for damaged in ("{not json", "[1]", '{"number": 0, "start_money": 5, "elapsed": 9.0}'):  # (the last: the old one-session file)
    open(path, "w").write(damaged)
    assert Session(path).chars == {}                     # starts fresh, no crash

# fights: each one's damage per second is kept once the fight is over and the meter shows it
f = Session(path)
for i, (combat, dps, damage, xp, more) in enumerate([
        (False, 150, 2394, 10, {}),                  # the meter still holds a fight from before the bridge started: not ours
        (True, 150, 2394, 10, {}), (True, 0, 0, 10, {}),   # (the meter is read less often than the combat flag)
        (False, 0, 0, 20, {}), (False, 135, 2565, 20, {}), (False, 135, 2565, 20, {}),   # over: one fight, however long its figure stays
        (True, 0, 0, 20, {}), (False, 160, 800, 30, {}),
        (True, 0, 0, 30, {}), (False, 0, 0, 30, {}),       # no damage done: nothing to keep
        (True, 0, 0, 30, {}), (False, 23, 90, 30, {}),     # something aggroed in passing, the pet hit it: no XP, not a fight
        (True, 0, 0, 30, {}), (False, 99, 400, 30, {"instance": True}),   # ... but in a dungeon every fight counts
        (True, 0, 0, 30, {}), (False, 77, 300, 30, {"xp_max": 0}),        # ... and at the level cap, with no XP to go by
        (True, 0, 0, 30, {}), (False, 0, 0, 5, {"level": 49}), (False, 160, 801, 5, {"level": 49})]):   # a level gained; the same dps again
    f.frame({**STATE, "combat": combat, "dps": dps, "damage": damage, "xp": xp, "xp_max": 100, **more}, 3000.0 + i)
assert f.fights == [135, 160, 99, 77, 160]
f.frame(dict(STATE, combat=False, dps=160, damage=801), 3020.0)                 # (saves)
g = Session(path)
g.frame(dict(STATE, combat=False, dps=160, damage=801), 3030.0)
assert g.fights == [135, 160, 99, 77, 160]                                       # a restart keeps them, and adds none
assert document(dict(STATE, combat=False), g, None, {}, 3030.0)["fights"] == [135, 160, 99, 77, 160]
g.frame(dict(STATE, session=5), 3040.0)
assert g.fights == []                                                            # /dpl reset
for i in range(200):
    g.frame(dict(STATE, session=5, combat=i % 2 == 0, dps=i % 2 * (65000 + i), damage=i, xp=i // 2), 3050.0 + i)
assert len(g.fights) == 60 and g.fights[-1] == 65199

# professions: the strip holds one at a time; the session puts them together and counts the points gained
def prof(count, index=0, name="Skinning", rank=100, top=150, bonus=0):
    return {"prof_count": count, "prof": {"index": index, "name": name, "rank": rank, "max": top, "bonus": bonus}}


ppath = os.path.join(tmp, "profs.json")
q = Session(ppath)
q.frame(STATE, 5000.0)
assert q.professions() == []                                           # an addon from before, or a character with none
q.frame({**STATE, **prof(3, 1, "Fishing", 150, 150, 75)}, 5001.0)      # the slots come in any order
q.frame({**STATE, **prof(3, 0, "Skinning", 241, 300)}, 5002.0)
q.frame({**STATE, "prof_count": 3, "prof": None}, 5003.0)              # a slot whose name the client hasn't given yet
assert q.professions() == [{"name": "Skinning", "rank": 241, "max": 300, "bonus": 0, "gained": 0},
                           {"name": "Fishing", "rank": 150, "max": 150, "bonus": 75, "gained": 0}]
q.frame({**STATE, **prof(3, 0, "Skinning", 244, 300)}, 5004.0)
assert q.professions()[0]["gained"] == 3
q.frame({**STATE, **prof(3, 0, "Skinning", 244, 300)}, 5020.0)         # (saves)
r = Session(ppath)                                                      # a restart keeps where the session began
r.frame({**STATE, **prof(3, 0, "Skinning", 245, 300)}, 5030.0)
assert r.professions() == [{"name": "Skinning", "rank": 245, "max": 300, "bonus": 0, "gained": 4}]
r.frame({**STATE, **prof(3, 1, "Fishing", 150, 150, 75)}, 5031.0)
r.frame({**STATE, **prof(3, 2, "Cooking", 10, 75)}, 5032.0)
r.frame({**STATE, **prof(2, 1, "Fishing", 150, 150)}, 5033.0)          # one dropped: its row goes
assert [p["name"] for p in r.professions()] == ["Skinning", "Fishing"]
r.frame({**STATE, **prof(3, 2, "Cooking", 1, 75)}, 5034.0)             # learned again from the start: never a negative gain
assert r.professions()[2] == {"name": "Cooking", "rank": 1, "max": 75, "bonus": 0, "gained": 0}
r.frame({**STATE, **prof(3, 2, "Cooking", 4, 75)}, 5035.0)
assert r.professions()[2]["gained"] == 3
r.frame({**DRUID, **prof(1, 0, "Herbalism", 60, 75)}, 5040.0)          # another character: only its own
assert r.professions() == [{"name": "Herbalism", "rank": 60, "max": 75, "bonus": 0, "gained": 0}]
r.frame({**STATE, "prof_count": 3, "prof": None}, 5050.0)              # back: nothing shown until its slots arrive again
assert r.professions() == []
r.frame({**STATE, **prof(3, 0, "Skinning", 246, 300)}, 5051.0)
assert r.professions()[0]["gained"] == 5                                # ... counted from where its session began
r.frame({**STATE, "session": 4, **prof(3, 0, "Skinning", 246, 300)}, 5052.0)    # /dpl reset: the gains start over
assert r.professions()[0]["gained"] == 0
assert document({**STATE, "session": 4}, r, None, {}, 5052.0)["professions"] == r.professions()

# a slot the addon couldn't read (no cap) is no reading: it isn't shown, and doesn't move where the session began
z = Session(ppath)
z.frame({**STATE, "session": 4, **prof(3, 0, "Skinning", 0, 0)}, 6000.0)
assert z.professions() == []
z.frame({**STATE, "session": 4, **prof(3, 0, "Skinning", 247, 300)}, 6001.0)
assert z.professions() == [{"name": "Skinning", "rank": 247, "max": 300, "bonus": 0, "gained": 1}]   # from 246, not from 0

# prices: Auctionator first, then the override file
p = pr.Prices(os.path.join(tmp, "missing.lua"), "PvE Horde", os.path.join(tmp, "override.json"))
p.refresh()
assert p.get(4304) is None and p.as_of is None
json.dump({"4291": 500, "4304": 1}, open(p.override_path, "w"))
p.refresh()
p.items = {"4304": {"m": 2000}, "8193": {"m": 40000}}    # as auctionator_prices.load would give
assert p.get(4304) == 2000 and p.get("4291") == 500 and p.get(1) is None

# the posted document
s = Session()
s.frame(STATE, 0.0)
s.frame(STATE, 20.0)
s.frame(STATE, 40.0)
s.frame(dict(STATE, money=103_600), 60.0)
doc = document(dict(STATE, money=103_600), s, p, {"4304": "Thick Leather"}, 60.0)
assert doc["session"] == {"seconds": 60, "paused": False, "gold": 3600, "gold_per_hour": 216000}
assert [i["id"] for i in doc["items"]] == [4304, 4291, 999]   # biggest pile value first, unpriced last
assert doc["items"][0] == {"id": 4304, "name": "Thick Leather", "bag": 46, "looted": 10, "per_hour": 600.0,
                           "price": 2000, "value": 92000}
assert doc["items"][2] == {"id": 999, "name": "Item 999", "bag": 2, "looted": 2, "per_hour": 120.0, "price": None,
                           "value": None}
assert doc["bag_value"] == 92000 + 1500 and doc["loot_value"] == 20000 and doc["loot_value_per_hour"] == 1_200_000
assert doc["last_update"] == 60 and doc["more_items"] == 0 and doc["zone"] == "Tanaris" and "seq" not in doc
s.fights = [65535] * 60
s.profs = {i: {"name": "Jewelcraftingsmith", "rank": 65535, "max": 65535, "bonus": 65535} for i in range(6)}
s.prof_start = {"Jewelcraftingsmith": 0}
full = dict(STATE, items=[{"id": i, "bag": 60000, "looted": 60000} for i in range(100000, 100024)])
big = document(full, s, None, {str(i): "A Very Long Item Name Here" for i in range(100000, 100024)}, 60.0)
assert len(big["items"]) == 10 and big["more_items"] == 14 and big["bag_value"] == 0 and len(big["professions"]) == 6
assert len(json.dumps(big)) < 4096                            # the aggregator's limit, at the worst case
print("ok")
