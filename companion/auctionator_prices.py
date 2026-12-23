"""Read live AH prices from Auctionator's SavedVariables (WoW: Forever).

Verified against a real file on 2026-12-06 (AUCTIONATOR_PRICE_DATABASE __dbversion 8).

Format notes
------------
- AUCTIONATOR_PRICE_DATABASE[<db key>] = { "<chunk>", "<chunk>", ..., serialized = true }
  e.g. key "PvE Horde" (Forever is realmless, so the key is ruleset + faction).
- Each chunk is a Lua string literal holding a CBOR map (up to 10,000 items per chunk).
  Merge all chunk maps to get the full database.
- Item keys: "<itemID>" for normal items, "gr:<itemID>:<itemLevel>" for gear.
- Each item value:
    m = most recent minimum buyout, in copper
    h = { "<day>": minimum buyout seen that day }
    l = { "<day>": lowest price seen that day } (can be empty)
    a = { "<day>": quantity available that day }
  where <day> = floor((unix_time - 1577836800) / 86400), i.e. days since 2020-01-01 UTC.
- The game only writes this file on /reload, logout, or exit, so prices are as fresh as
  the last Auctionator scan followed by a reload.

Usage: python auctionator_prices.py Auctionator.lua [itemID ...]
Requires: pip install cbor2
"""
import re
import sys
import time

import cbor2

AUCTIONATOR_EPOCH = 1577836800  # 2020-01-01 UTC


def lua_unescape(raw: bytes) -> bytes:
    """Undo the escaping WoW applies to string literals in SavedVariables."""
    simple = {ord("n"): 10, ord("t"): 9, ord("r"): 13, ord("a"): 7, ord("b"): 8,
              ord("f"): 12, ord("v"): 11, ord("\\"): 92, ord('"'): 34, ord("'"): 39, 10: 10}
    out = bytearray()
    i, n = 0, len(raw)
    while i < n:
        c = raw[i]
        if c != 92:
            out.append(c)
            i += 1
            continue
        d = raw[i + 1]
        if 48 <= d <= 57:  # \ddd decimal escape
            j = i + 1
            while j < n and j < i + 4 and 48 <= raw[j] <= 57:
                j += 1
            out.append(int(raw[i + 1:j]))
            i = j
        else:
            out.append(simple[d])
            i += 2
    return bytes(out)


def _s(x):
    return x.decode("latin1") if isinstance(x, bytes) else str(x)


def _clean(v):
    if isinstance(v, dict):
        return {_s(k): _clean(x) for k, x in v.items()}
    if isinstance(v, list):  # empty Lua tables come through as []
        return {}
    return v


def load(path: str) -> dict:
    """Return {db_key: {item_key: entry}} for every key in the price database."""
    src = open(path, "rb").read().replace(b"\r\n", b"\n")
    start = src.index(b"AUCTIONATOR_PRICE_DATABASE = {")
    end = src.index(b"\nAUCTIONATOR_", start + 10)
    block = src[start:end]
    result = {}
    for m in re.finditer(rb'\["([^"]+)"\] = \{\n(.*?)\n\["serialized"\] = true,', block, re.S):
        merged = {}
        for lit in re.findall(rb'"((?:[^"\\]|\\.|\\\n)*)",?\n', m.group(2) + b"\n", re.S):
            merged.update(cbor2.loads(lua_unescape(lit)))
        result[m.group(1).decode()] = {_s(k): _clean(v) for k, v in merged.items()}
    return result


def today_day() -> int:
    return int((time.time() - AUCTIONATOR_EPOCH) // 86400)


def fmt(copper: int) -> str:
    g, rem = divmod(int(copper), 10000)
    s, c = divmod(rem, 100)
    return (f"{g}g " if g else "") + f"{s}s {c:02d}c"


if __name__ == "__main__":
    db = load(sys.argv[1])
    for key, items in db.items():
        print(f"{key}: {len(items)} items (today = day {today_day()})")
        for iid in sys.argv[2:]:
            e = items.get(iid)
            if not e:
                print(f"  {iid}: not in database")
                continue
            hist = ", ".join(f"{d}: {fmt(p)}" for d, p in sorted(e.get("h", {}).items()))
            print(f"  {iid}: now {fmt(e['m'])}   by day: {hist}")
