"""The farming session: its clock, gold earned and per-hour rates. Pure: the caller passes the time in."""
import json
import os

PAUSE_AFTER = 30.0   # seconds without a valid frame before the session clock stops
MIN_FOR_RATE = 60.0  # no per-hour figures until the session is this old (they'd be wild)
MAX_FIGHTS = 60      # the panel's graph has this many points


class Session:
    """Counts only time the game was sending frames. The addon's session number (bumped by /dpl reset)
    starts a new session; so does the first frame ever. State is saved, so a bridge or PC restart carries on.

    Each character has its own session (the frame's character ID): logging into another one picks up where
    that one left off, with its own clock and its own purse to count gold from.
    """

    def __init__(self, path: str | None = None):
        self.path = path
        self.chars = {}         # character ID as text -> {"number", "start_money", "elapsed"}, as saved
        self.char = None        # whose session the three below are
        self.number = None      # the addon's session number this state belongs to
        self.start_money = 0
        self.elapsed = 0.0      # seconds of play
        self.fights = []        # each fight's damage per second this session, oldest first, the last MAX_FIGHTS
        self.fought = False     # in a fight, or after one whose figures haven't come yet
        self.meter = None       # the damage meter's (dps, damage) as last read out of combat: a change is a new fight
        self.xp = self.xp_before = None  # (level, XP) as last seen out of combat; as it was when the fight began
        self.profs = {}         # the professions as their slots arrive: slot index -> {"name", "rank", "max", "bonus"}
        self.prof_start = {}    # each one's level when first seen this session, by name: the points gained count from it
        self.last_frame = None  # when the last valid frame arrived (this run only)
        self.saved_at = 0.0
        if path and os.path.exists(path):
            try:
                with open(path, encoding="utf-8") as f:
                    d = json.load(f)
                # (a file from before characters had their own holds one session, whose it can't say: dropped)
                self.chars = {k: v for k, v in d.items() if isinstance(v, dict)}
            except (OSError, ValueError, AttributeError):
                pass  # unreadable: the next frame starts a fresh session

    def _keep(self) -> None:
        if self.char is not None:
            self.chars[self.char] = {"number": self.number, "start_money": self.start_money, "elapsed": self.elapsed,
                                     "fights": self.fights, "prof_start": self.prof_start}

    def frame(self, state: dict, now: float) -> None:
        """A valid frame arrived."""
        char = str(state.get("char", 0))
        if char != self.char:  # another character logged in (or the first frame of this run)
            self._keep()
            c = self.chars.get(char, {})
            self.char, self.number = char, c.get("number")
            self.start_money, self.elapsed = c.get("start_money", 0), c.get("elapsed", 0.0)
            self.fights, self.fought, self.meter = list(c.get("fights", [])), False, None
            self.xp = self.xp_before = None
            self.profs, self.prof_start = {}, dict(c.get("prof_start", {}))  # its own, as its slots arrive
            self.last_frame, self.saved_at = None, 0.0  # the login screen in between isn't play
        if state["session"] != self.number:
            self.number, self.start_money, self.elapsed = state["session"], state["money"], 0.0
            self.fights, self.saved_at = [], 0.0
            self.prof_start = {p["name"]: p["rank"] for p in self.profs.values()}
        elif self.last_frame is not None and now - self.last_frame < PAUSE_AFTER:
            self.elapsed += now - self.last_frame
        # The game hides the damage meter during a fight (it reads 0): the fight's figure comes once it's over.
        meter = (state.get("dps", 0), state.get("damage", 0))
        xp = (state.get("level"), state.get("xp"))
        if state.get("combat"):
            if not self.fought:
                self.xp_before = self.xp
            self.fought = True
        elif self.fought and meter[0] > 0 and meter != self.meter:
            # A fight counts when it earned XP, or anywhere in an instance. Not something that only aggroed
            # in passing: a few hits from a pet would read as a terrible fight.
            # ponytail: at the level cap there is no XP to go by (XP needed reads 0), so every fight counts there.
            if state.get("instance") or not state.get("xp_max") or xp != self.xp_before:
                self.fights = (self.fights + [meter[0]])[-MAX_FIGHTS:]
            self.fought, self.meter = False, meter
        elif not self.fought:
            self.meter = meter  # (also the first look after a start: the fight already on the meter isn't a new one)
        if not state.get("combat"):
            self.xp = xp
        # One profession a frame. A slot past the count is one the character no longer has.
        count, prof = state.get("prof_count", 0), state.get("prof")
        self.profs = {i: p for i, p in self.profs.items() if i < count}
        if prof and prof["index"] < count and prof["max"]:  # (no cap: a reading the addon couldn't make)
            self.profs[prof["index"]] = {k: prof[k] for k in ("name", "rank", "max", "bonus")}
            # (a level under where it began: dropped and learned again, so it begins there)
            if prof["rank"] < self.prof_start.setdefault(prof["name"], prof["rank"]):
                self.prof_start[prof["name"]] = prof["rank"]
        self.last_frame = now
        if self.path and now - self.saved_at >= 10:
            self.saved_at = now
            tmp = self.path + ".tmp"
            self._keep()
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(self.chars, f)
            os.replace(tmp, self.path)

    def paused(self, now: float) -> bool:
        return self.last_frame is None or now - self.last_frame >= PAUSE_AFTER

    def per_hour(self, amount: float) -> float | None:
        return amount * 3600 / self.elapsed if self.elapsed >= MIN_FOR_RATE else None

    def professions(self) -> list:
        """The character's professions in the game's order, each with the points gained this session."""
        return [{**p, "gained": p["rank"] - self.prof_start.get(p["name"], p["rank"])} for _, p in sorted(self.profs.items())]

    def snapshot(self, state: dict, now: float) -> dict:
        gold = state["money"] - self.start_money
        rate = self.per_hour(gold)
        return {"seconds": int(self.elapsed), "paused": self.paused(now), "gold": gold,
                "gold_per_hour": None if rate is None else round(rate)}


SHOWN_ITEMS = 10  # the panel's list is short; the totals still cover everything


def document(state: dict, session: Session, prices, names: dict, now: float) -> dict:
    """What the bridge posts for the panel: the decoded state plus the session and price figures.

    prices is a prices.Prices or None (no Auctionator file configured); names maps item ID text to a name.
    Money is in copper throughout. Items are the most valuable piles first; unpriced ones last.
    """
    items, bag_value, loot_value = [], 0, 0
    for it in state["items"]:
        price = prices.get(it["id"]) if prices else None
        value = None if price is None else price * it["bag"]
        bag_value += value or 0
        loot_value += (price or 0) * it["looted"]
        rate = session.per_hour(it["looted"])
        items.append({"id": it["id"], "name": names.get(str(it["id"]), f"Item {it['id']}"), "bag": it["bag"],
                      "looted": it["looted"], "per_hour": None if rate is None else round(rate, 1),
                      "price": price, "value": value})
    items.sort(key=lambda i: (i["value"] is None, -(i["value"] or 0), -i["looted"], i["id"]))
    rate = session.per_hour(loot_value)
    doc = {k: state[k] for k in ("level", "zone", "subzone", "combat", "dead", "resting", "mounted", "flying", "sticky", "mail",
                                 "xp", "xp_max", "rested", "money", "bag_free", "bag_total", "durability", "dps", "damage", "stats", "ammo")}
    doc.update(last_update=int(now), session=session.snapshot(state, now), fights=session.fights,
               professions=session.professions(), items=items[:SHOWN_ITEMS],
               more_items=max(0, len(items) - SHOWN_ITEMS), bag_value=bag_value, loot_value=loot_value,
               loot_value_per_hour=None if rate is None else round(rate),
               prices_as_of=prices.as_of if prices else None)
    return doc
