"""Run: python test_actions.py  (plain asserts; Windows only. Reads the player's and the microphone's state but
never changes them, and opens no window.)"""
import ctypes
import os
import sys
import tempfile
import time

import actions

tmp = tempfile.mkdtemp()
mark = os.path.join(tmp, "ran.txt")
acts, problems = actions.load([
    {"id": "py", "name": "Python", "type": "launch", "path": sys.executable,
     "args": ["-c", f"open(r'{mark}', 'w').write('x; y && z')"]},
    {"id": "gone", "type": "launch", "path": os.path.join(tmp, "nope.exe")},
    {"id": "nofolder", "type": "folder", "path": os.path.join(tmp, "nope")},
    {"id": "link", "type": "open", "target": "steam://rungameid/1"},
    {"id": "play", "type": "media", "command": "play_pause"},
    {"id": "next", "type": "media", "command": "next"},
    {"id": "mic", "type": "mic_mute"},
    {"id": "py", "type": "folder", "path": tmp},                    # the id again
    {"id": "Bad Id", "type": "folder", "path": tmp},
    {"id": "what", "type": "sendkeys", "keys": "{F5}"},             # no such type, and there never will be
    {"id": "nopath", "type": "launch"},
    {"id": "args", "type": "launch", "path": "x.exe", "args": "one string"},
    {"id": "media", "type": "media", "command": "volume_up"},
    "not an object",
    {"id": "odd", "type": []},
    {"id": "odd2", "type": "media", "command": []},
])
assert list(acts) == ["py", "gone", "nofolder", "link", "play", "next", "mic"], list(acts)
assert len(problems) == 9 and "already used" in problems[0] and "sendkeys" not in acts, problems
assert all(f"action {n}" in p for n, p in zip(range(8, 17), problems))

cat = actions.catalogue(acts)
assert cat[0] == {"id": "py", "name": "Python", "type": "launch", "stateful": False, "icon": "launch"}
assert [c["icon"] for c in cat[4:]] == ["play", "next", "mute"]
assert [c["id"] for c in cat if c["stateful"]] == ["play", "mic"]
assert not any("path" in c or "target" in c or "args" in c for c in cat)   # what runs stays on the PC

acts["py"].run()                                                           # runs; arguments reach it untouched
for _ in range(50):
    if os.path.exists(mark) and open(mark).read():
        break
    time.sleep(0.1)
assert open(mark).read() == "x; y && z"
for bad in ("gone", "nofolder"):
    try:
        acts[bad].run()
        raise AssertionError(bad + " ran")
    except actions.ActionError as e:
        assert str(e)

for stateful in ("play", "mic"):                                           # read only
    s = acts[stateful].state()
    assert s is None or (isinstance(s["on"], bool) and isinstance(s["text"], str)), s
assert acts["next"].state() is None and acts["py"].state() is None

# As the .exe: Windows looks for DLLs in the app's unpacked folder first, and a program it starts would inherit
# that. A launch lifts it for the moment of starting, and puts it back.
kernel32 = ctypes.windll.kernel32


def dll_dir() -> str:
    buf = ctypes.create_unicode_buffer(1024)
    kernel32.GetDllDirectoryW(1024, buf)
    return buf.value


seen = os.path.join(tmp, "dlldir.txt")
child = ("import ctypes; b = ctypes.create_unicode_buffer(1024); ctypes.windll.kernel32.GetDllDirectoryW(1024, b); "
         f"open(r'{seen}', 'w').write('[' + b.value + ']')")
probe = actions.load([{"id": "probe", "type": "launch", "path": sys.executable, "args": ["-c", child]}])[0]["probe"]
sys._MEIPASS = tmp
kernel32.SetDllDirectoryW(tmp)
try:
    probe.run()
    assert dll_dir() == tmp, dll_dir()                                     # the app's own is back
    for _ in range(50):
        if os.path.exists(seen) and open(seen).read():
            break
        time.sleep(0.1)
    assert open(seen).read() == "[]", open(seen).read()                    # the started program got Windows' own
finally:
    kernel32.SetDllDirectoryW(None)
    del sys._MEIPASS
print("ok")
