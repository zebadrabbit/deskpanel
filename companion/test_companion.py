"""Run: python test_companion.py  (plain asserts)"""
import json
import os
import tempfile
import threading

from companion import App


class Fake:  # stands in for bridge.Bridge: counts how many run at once
    running = most = made = 0
    lock = threading.Lock()

    def __init__(self, cfg, data_dir):
        Fake.made += 1
        self.started = threading.Event()

    def status(self):
        return "reading"

    def run(self, stop):
        with Fake.lock:
            Fake.running += 1
            Fake.most = max(Fake.most, Fake.running)
        self.started.set()
        stop.wait()
        with Fake.lock:
            Fake.running -= 1


path = os.path.join(tempfile.mkdtemp(), "companion.json")
app = App(path, bridge_cls=Fake)
app.start()                                     # first run: the example, the bridge off
assert app.status_lines() == ["Server: not set", "WoW bridge: off"] and Fake.made == 0

with open(path, encoding="utf-8") as f:
    cfg = json.load(f)
cfg["server"] = "http://example:8088"
cfg["wow"]["enabled"] = True
with open(path, "w", encoding="utf-8") as f:
    json.dump(cfg, f)
app.reload()
app.bridge.started.wait(2)
assert app.status_lines() == ["Server: example:8088 (buttons off: no token)", "WoW bridge: reading"]
assert Fake.running == 1
for _ in range(2):                              # a reload never leaves two running
    app.reload()
    app.bridge.started.wait(2)
assert Fake.most == 1 and Fake.running == 1 and Fake.made == 3

with open(path, "w", encoding="utf-8") as f:    # settings that don't parse: no bridge, no crash
    f.write("{nope")
app.reload()
assert app.status_lines() == ["settings: error (see log)", "WoW bridge: off"] and Fake.running == 0
app.stop()

class FakeChannel:  # stands in for channel.Channel
    made = []

    def __init__(self, server, token, acts, seen_path=None):
        FakeChannel.made.append((server, token, sorted(acts)))

    def status(self):
        return "connected"

    def run(self, stop):
        stop.wait()


cfg.update(token="tok", actions=[{"id": "dl", "type": "folder", "path": "C:/"}, {"id": "x", "type": "nope"}])
cfg["wow"]["enabled"] = False
with open(path, "w", encoding="utf-8") as f:
    json.dump(cfg, f)
app = App(path, bridge_cls=Fake, channel_cls=FakeChannel)   # a token: the channel runs, with the good actions
app.start()
assert FakeChannel.made == [("http://example:8088", "tok", ["dl"])]
assert app.status_lines() == ["Server: example:8088 (connected)", "Actions: 1, 1 skipped (see log)", "WoW bridge: off"]
app.reload()
assert len(FakeChannel.made) == 2 and len(app.workers) == 1
app.stop()
assert app.workers == [] and app.channel is None
print("ok")
