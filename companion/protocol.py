"""DeskpanelLink strip protocol, version 5 (see ../wow/PROTOCOL.md). Pure functions: no screen, no network."""
import struct

VERSION = 5
SYNC = ((0xD3, 0x5A, 0x1C), (0x2E, 0xA7, 0xE4))
NBLOCKS = 118
FRAME_LEN = 348
MIN_BLOCK, MAX_BLOCK = 3, 16
SYNC_TOLERANCE = 2
ITEM_SLOTS = 24
PROF_SLOTS = 6
# version .. subzone, then the name slot (item ID, name) and the number of items: 100 bytes
_HEAD = struct.Struct(">BBBIIIIBBBB24s24sI24sB")
_ITEM = struct.Struct(">IHH")  # item ID, in the bags, looted this session
# more flags, the fight's damage per second and total, five stats, attack power, crit in tenths, armor,
# ammunition (65535 = none), the character's ID
_TAIL = struct.Struct(">BHI5HHHHHI")
# the profession slot: how many the character has, which one this is, its level, cap, bonus and name
_PROF = struct.Struct(">BBHHH18s")
STATS = ("strength", "agility", "stamina", "intellect", "spirit")


def crc8(data: bytes) -> int:
    c = 0
    for b in data:
        c ^= b
        for _ in range(8):
            c = ((c << 1) ^ 0x07) & 0xFF if c & 0x80 else (c << 1) & 0xFF
    return c


def _text(s: str, n: int = 24) -> bytes:
    return bytes(b if 32 <= b <= 126 else 63 for b in s.encode("utf-8"))[:n]


def _untext(b: bytes) -> str:
    return b.rstrip(b"\0").decode("ascii", "replace")


def encode(state: dict, seq: int) -> bytes:
    """Build a frame the way the addon does. The tests and demos use it; the bridge only decodes."""
    f = state.get
    flags = (f("combat", 0) and 1) | (f("dead", 0) and 2) | (f("resting", 0) and 4) | (f("mounted", 0) and 8)
    flags |= (f("session", 0) & 15) << 4
    items = list(f("items", []))[:ITEM_SLOTS]
    name_id, name = f("name") or (0, "")
    body = _HEAD.pack(VERSION, seq & 255, f("level", 0), f("xp", 0), f("xp_max", 0), f("rested", 0), f("money", 0),
                      f("bag_free", 0), f("bag_total", 0), flags, f("durability", 255),
                      _text(f("zone", "")), _text(f("subzone", "")), name_id, _text(name), len(items))
    for i in items + [{"id": 0, "bag": 0, "looted": 0}] * (ITEM_SLOTS - len(items)):
        body += _ITEM.pack(i["id"], min(i["bag"], 65535), min(i["looted"], 65535))
    # /dpl auto; on a flight path; mail waiting; in an instance
    more = (f("sticky", 0) and 1) | (f("flying", 0) and 2) | (f("mail", 0) and 4) | (f("instance", 0) and 8)
    st = f("stats") or {}
    body += _TAIL.pack(more, f("dps", 0), f("damage", 0), *(st.get(k, 0) for k in STATS), st.get("attack_power", 0),
                       round(st.get("crit", 0) * 10), st.get("armor", 0), 65535 if f("ammo") is None else f("ammo"), f("char", 0))
    prof = f("prof") or {}
    body += _PROF.pack(f("prof_count", 0), prof.get("index", 0), prof.get("rank", 0), prof.get("max", 0),
                       prof.get("bonus", 0), _text(prof.get("name", ""), 18))
    return body + bytes([crc8(body)])


def parse(frame: bytes) -> dict | None:
    """Decode a frame; None when the length, version or checksum is wrong."""
    if len(frame) != FRAME_LEN or frame[0] != VERSION or crc8(frame[:-1]) != frame[-1]:
        return None
    (_, seq, level, xp, xp_max, rested, money, free, total, flags, dur, zone, subzone,
     name_id, name, count) = _HEAD.unpack_from(frame)
    items = []
    for n in range(min(count, ITEM_SLOTS)):
        iid, bag, looted = _ITEM.unpack_from(frame, _HEAD.size + n * _ITEM.size)
        if iid:
            items.append({"id": iid, "bag": bag, "looted": looted})
    name = _untext(name)
    tail = _HEAD.size + ITEM_SLOTS * _ITEM.size
    more, dps, damage, *stats, ap, crit, armor, ammo, char = _TAIL.unpack_from(frame, tail)
    profs, index, rank, cap, bonus, prof = _PROF.unpack_from(frame, tail + _TAIL.size)
    profs, prof = min(profs, PROF_SLOTS), _untext(prof)
    return {
        "seq": seq, "level": level, "xp": xp, "xp_max": xp_max, "rested": rested, "money": money,
        "bag_free": free, "bag_total": total,
        "combat": bool(flags & 1), "dead": bool(flags & 2), "resting": bool(flags & 4), "mounted": bool(flags & 8),
        "sticky": bool(more & 1), "flying": bool(more & 2), "mail": bool(more & 4), "instance": bool(more & 8),
        "dps": dps, "damage": damage, "ammo": None if ammo == 65535 else ammo,
        "stats": dict(zip(STATS, stats), attack_power=ap, crit=crit / 10, armor=armor),
        "session": flags >> 4, "char": char, "durability": None if dur == 255 else dur,
        "zone": _untext(zone), "subzone": _untext(subzone),
        "name": (name_id, name) if name_id and name else None,
        "items": items,
        # one profession a frame, taking turns; None with none to hold, or while the client has no name for it
        "prof_count": profs,
        "prof": {"index": index, "name": prof, "rank": rank, "max": cap, "bonus": bonus} if index < profs and prof else None,
    }


def _near(a, b) -> bool:
    return all(abs(x - y) <= SYNC_TOLERANCE for x, y in zip(a, b))


def read_strip(px, width: int, height: int) -> bytes | None:
    """Find the strip at the image's top-left and return its frame bytes, or None when it isn't there.

    px(x, y) returns (r, g, b). The block size is the width of sync block 1.
    """
    if height < MIN_BLOCK:
        return None
    w = 0
    while w < min(width, MAX_BLOCK + 1) and _near(px(w, 1), SYNC[0]):
        w += 1
    if not MIN_BLOCK <= w <= MAX_BLOCK or NBLOCKS * w > width or w > height:
        return None
    mid = w // 2
    if not _near(px(w + mid, mid), SYNC[1]):
        return None
    out = bytearray()
    for i in range(2, NBLOCKS):
        out += bytes(px(i * w + mid, mid))
    return bytes(out)
