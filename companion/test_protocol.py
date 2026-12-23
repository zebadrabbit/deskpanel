"""Run: python test_protocol.py  (plain asserts, no test framework needed)"""
import protocol as p

STATE = {
    "level": 48, "xp": 11061, "xp_max": 135100, "rested": 9226, "money": 670237,
    "bag_free": 4, "bag_total": 52, "combat": True, "resting": False, "mounted": True, "dead": False, "sticky": True, "flying": True, "mail": True, "instance": True,
    "session": 9, "char": 0xDEADBEEF, "durability": 81, "dps": 150, "damage": 2394, "ammo": 1432,
    "stats": {"strength": 53, "agility": 80, "stamina": 61, "intellect": 30, "spirit": 41, "attack_power": 440,
              "crit": 3.3, "armor": 1210}, "zone": "Badlands", "subzone": "The Dustbowl",
    "name": (4304, "Thick Leather"),
    "prof_count": 5, "prof": {"index": 3, "name": "Leatherworking", "rank": 212, "max": 225, "bonus": 15},
    "items": [{"id": 4304, "bag": 46, "looted": 37}, {"id": 13926, "bag": 1, "looted": 0},
              {"id": 8154, "bag": 70000, "looted": 9}],
}


def image(frame: bytes, block: int, noise: int = 0):
    """A px(x, y) over a rendered strip with a black screen around it; noise shifts the sync colours."""
    colours = [tuple(c + noise for c in s) for s in p.SYNC]
    colours += [tuple(frame[i:i + 3]) for i in range(0, len(frame), 3)]
    width, height = 2000, 16

    def px(x, y):
        return colours[x // block] if y < block and x // block < len(colours) else (0, 0, 0)
    return px, width, height


assert p.crc8(b"123456789") == 0xF4

frame = p.encode(STATE, 300)
assert len(frame) == p.FRAME_LEN == (p.NBLOCKS - 2) * 3 == 348
got = p.parse(frame)
assert got["seq"] == 300 % 256 and got["session"] == 9 and got["char"] == 0xDEADBEEF
for key in ("level", "xp", "xp_max", "rested", "money", "bag_free", "bag_total", "combat", "resting",
            "mounted", "dead", "sticky", "flying", "mail", "instance", "durability", "zone", "subzone", "dps", "damage", "stats", "ammo"):
    assert got[key] == STATE[key], key
assert got["items"] == [{"id": 4304, "bag": 46, "looted": 37}, {"id": 13926, "bag": 1, "looted": 0},
                        {"id": 8154, "bag": 65535, "looted": 9}]
assert got["name"] == (4304, "Thick Leather")
assert got["prof_count"] == 5 and got["prof"] == STATE["prof"]
many = p.parse(p.encode({"items": [{"id": i, "bag": i, "looted": 0} for i in range(1, 40)]}, 0))
assert len(many["items"]) == p.ITEM_SLOTS and many["name"] is None

for block in (3, 4, 5, 8, 16):
    for noise in (-2, 0, 2):
        assert p.read_strip(*image(frame, block, noise)) == frame, (block, noise)
assert p.read_strip(*image(frame, 4, 3)) is None            # sync too far off
assert p.read_strip(*image(frame, 2)) is None               # blocks too small to trust
assert p.read_strip(lambda x, y: (0, 0, 0), 1800, 16) is None
assert p.read_strip(*image(frame, 16)[:1], 1500, 16) is None      # window too narrow for the whole strip  # no strip (loading screen)

torn = bytearray(frame)
torn[40] ^= 1
assert p.parse(bytes(torn)) is None                          # a torn capture fails the checksum
old = bytes([4]) + frame[1:-1]                               # the version before, its checksum good
assert p.parse(old + bytes([p.crc8(old)])) is None           # unknown version
assert p.parse(frame[:-1]) is None

odd = p.parse(p.encode({"zone": "Zul'Farrak", "subzone": "Übergang"}, 0))
assert odd["zone"] == "Zul'Farrak" and odd["subzone"] == "??bergang" and odd["durability"] is None and odd["ammo"] is None

# the profession slot: one profession at a time, its name cut to 18 bytes
def prof(count, **kw):
    return p.parse(p.encode({"prof_count": count, "prof": {"index": 0, "name": "Fishing", "rank": 150, "max": 150, "bonus": 75, **kw}}, 0))


assert prof(1)["prof"] == {"index": 0, "name": "Fishing", "rank": 150, "max": 150, "bonus": 75}
assert prof(1, name="Jewelcraftingsmithery")["prof"]["name"] == "Jewelcraftingsmith"
assert prof(1, name="Ingénierie")["prof"]["name"] == "Ing??nierie"
assert odd["prof_count"] == 0 and odd["prof"] is None       # a character with none
assert prof(0)["prof"] is None                               # nothing to hold: the slot's bytes mean nothing
assert prof(6, index=6)["prof"] is None and prof(6, index=5)["prof"]["index"] == 5
empty = prof(2, index=1, name="")                            # the client hasn't given the name yet
assert empty["prof_count"] == 2 and empty["prof"] is None
print("ok")
