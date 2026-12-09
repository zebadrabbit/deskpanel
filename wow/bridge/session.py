"""The farming session: its clock, gold earned and per-hour rates. Pure: the caller passes the time in."""
import json
import os

PAUSE_AFTER = 30.0   # seconds without a valid frame before the session clock stops
MIN_FOR_RATE = 60.0  # no per-hour figures until the session is this old (they'd be wild)


class Session:
    """Counts only time the game was sending frames. The addon's session number (bumped by /dpl reset)
    starts a new session; so does the first frame ever. State is saved, so a bridge or PC restart carries on.

    ponytail: one session for whoever is logged in. Switching characters mid-session makes "gold earned"
    the difference between two purses; /dpl reset after switching. Per-character sessions if that bites.
    """

    def __init__(self, path: str | None = None):
        self.path = path
        self.number = None      # the addon's session number this state belongs to
        self.start_money = 0
        self.elapsed = 0.0      # seconds of play
        self.last_frame = None  # when the last valid frame arrived (this run only)
        self.saved_at = 0.0
        if path and os.path.exists(path):
            try:
                with open(path, encoding="utf-8") as f:
                    d = json.load(f)
                self.number, self.start_money, self.elapsed = d["number"], d["start_money"], d["elapsed"]
            except (OSError, ValueError, KeyError):
                pass  # unreadable: the next frame starts a fresh session

    def frame(self, state: dict, now: float) -> None:
        """A valid frame arrived."""
        if state["session"] != self.number:
            self.number, self.start_money, self.elapsed = state["session"], state["money"], 0.0
            self.saved_at = 0.0
        elif self.last_frame is not None and now - self.last_frame < PAUSE_AFTER:
            self.elapsed += now - self.last_frame
        self.last_frame = now
        if self.path and now - self.saved_at >= 10:
            self.saved_at = now
            tmp = self.path + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump({"number": self.number, "start_money": self.start_money, "elapsed": self.elapsed}, f)
            os.replace(tmp, self.path)

    def paused(self, now: float) -> bool:
        return self.last_frame is None or now - self.last_frame >= PAUSE_AFTER

    def per_hour(self, amount: float) -> float | None:
        return amount * 3600 / self.elapsed if self.elapsed >= MIN_FOR_RATE else None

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
    doc.update(last_update=int(now), session=session.snapshot(state, now), items=items[:SHOWN_ITEMS],
               more_items=max(0, len(items) - SHOWN_ITEMS), bag_value=bag_value, loot_value=loot_value,
               loot_value_per_hour=None if rate is None else round(rate),
               prices_as_of=prices.as_of if prices else None)
    return doc
