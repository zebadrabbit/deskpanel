"""Auction-house prices for the bridge: Auctionator's file, reloaded when the game rewrites it."""
import json
import os

import auctionator_prices

class Prices:
    def __init__(self, path: str, db_key: str, override_path: str | None = None):
        self.path, self.db_key, self.override_path = path, db_key, override_path
        self.items: dict = {}
        self.override: dict = {}
        self.as_of: int | None = None  # the Auctionator file's mtime: how fresh the prices are
        self._mtimes = (None, None)

    def refresh(self) -> None:
        """Reload when either file changed. A file caught mid-write keeps the old prices and is retried."""
        mtimes = tuple(os.path.getmtime(p) if p and os.path.exists(p) else None
                       for p in (self.path, self.override_path))
        if mtimes == self._mtimes:
            return
        try:
            items = auctionator_prices.load(self.path).get(self.db_key, {}) if mtimes[0] else {}
            override = {}
            if mtimes[1]:
                with open(self.override_path, encoding="utf-8") as f:
                    override = {str(k): int(v) for k, v in json.load(f).items()}
        except Exception as e:  # the parser raises several kinds on a half-written file
            print(f"prices: not reloaded ({type(e).__name__}: {e}); keeping the old ones", flush=True)
            return
        self.items, self.override, self._mtimes = items, override, mtimes
        self.as_of = int(mtimes[0]) if mtimes[0] else None

    def get(self, item_id) -> int | None:
        """Copper for one of the item; Auctionator first, then prices_override.json, else None."""
        entry = self.items.get(str(item_id))
        if entry and entry.get("m"):
            return int(entry["m"])
        return self.override.get(str(item_id))

