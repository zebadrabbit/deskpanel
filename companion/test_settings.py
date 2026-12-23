"""Run: python test_settings.py  (plain asserts)"""
import os
import tempfile

import settings

tmp = tempfile.mkdtemp()
path = os.path.join(tmp, "sub", "companion.json")
cfg, err = settings.load(path)                      # first run: made from the example
assert err is None and os.path.exists(path)
assert cfg["wow"]["enabled"] is False and cfg["actions"] == []
assert settings.wow(cfg) is None                    # off by default

cfg["wow"].update(enabled=True, token="secret")
cfg["server"] = "http://example:8088"
on = settings.wow(cfg)
assert on["server"] == "http://example:8088" and on["token"] == "secret" and on["window_title"] == "World of Warcraft"
assert settings.wow(dict(cfg, server="")) is None   # nowhere to post to

bad = os.path.join(tmp, "bad.json")
with open(bad, "w", encoding="utf-8") as f:
    f.write('{"server": ')
cfg, err = settings.load(bad)                       # doesn't parse: no settings, and the file is left alone
assert cfg == {} and err and "bad.json" in err
with open(bad, encoding="utf-8") as f:
    assert f.read() == '{"server": '
with open(bad, "w", encoding="utf-8") as f:
    f.write("[1]")
assert settings.load(bad)[1]                        # not an object
print("ok")
