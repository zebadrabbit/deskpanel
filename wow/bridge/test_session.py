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
assert (again.number, again.start_money, again.elapsed) == (3, 100_000, 131.0)
again.frame(dict(STATE, session=4, money=250_000), 2000.0)
assert again.snapshot(dict(STATE, session=4, money=250_500), 2000.0)["gold"] == 500 and again.elapsed == 0
open(path, "w").write("{not json")
assert Session(path).number is None                      # a damaged file starts fresh, no crash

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
full = dict(STATE, items=[{"id": i, "bag": 60000, "looted": 60000} for i in range(100000, 100024)])
big = document(full, s, None, {str(i): "A Very Long Item Name Here" for i in range(100000, 100024)}, 60.0)
assert len(big["items"]) == 10 and big["more_items"] == 14 and big["bag_value"] == 0
assert len(json.dumps(big)) < 4096                            # the aggregator's limit, at the worst case
print("ok")
