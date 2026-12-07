"""DeskpanelLink strip protocol, version 2 (see ../PROTOCOL.md). Pure functions: no screen, no network."""
import struct

VERSION = 2
SYNC = ((0xD3, 0x5A, 0x1C), (0x2E, 0xA7, 0xE4))
NBLOCKS = 100
FRAME_LEN = 294
MIN_BLOCK, MAX_BLOCK = 3, 16
SYNC_TOLERANCE = 2
ITEM_SLOTS = 24
# version .. subzone, then the name slot (item ID, name) and the number of items: 100 bytes
_HEAD = struct.Struct(">BBBIIIIBBBB24s24sI24sB")
_ITEM = struct.Struct(">IHH")  # item ID, in the bags, looted this session


def crc8(data: bytes) -> int:
    c = 0
    for b in data:
        c ^= b
        for _ in range(8):
            c = ((c << 1) ^ 0x07) & 0xFF if c & 0x80 else (c << 1) & 0xFF
    return c


def _text(s: str) -> bytes:
    return bytes(b if 32 <= b <= 126 else 63 for b in s.encode("utf-8"))[:24]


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
    body += bytes([(f("sticky", 0) and 1) | (f("flying", 0) and 2)])  # bit 0: /dpl auto; bit 1: on a flight path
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
    return {
        "seq": seq, "level": level, "xp": xp, "xp_max": xp_max, "rested": rested, "money": money,
        "bag_free": free, "bag_total": total,
        "combat": bool(flags & 1), "dead": bool(flags & 2), "resting": bool(flags & 4), "mounted": bool(flags & 8),
        "sticky": bool(frame[-2] & 1), "flying": bool(frame[-2] & 2), "session": flags >> 4, "durability": None if dur == 255 else dur,
        "zone": _untext(zone), "subzone": _untext(subzone),
        "name": (name_id, name) if name_id and name else None,
        "items": items,
    }


def _near(a, b) -> bool:
    return all(abs(x - y) <= SYNC_TOLERANCE for x, y in zip(a, b))


def read_strip(px, width: int, height: int) -> bytes | None:
    """Find the strip at the image's top-left and return its 294 frame bytes, or None when it isn't there.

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
