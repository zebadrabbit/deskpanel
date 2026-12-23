"""Run: python test_bridge.py  (plain asserts; Windows only, as the bridge is)"""
import tempfile
import threading
import time

from bridge import Bridge, status_text

assert status_text(False, 99, None) == "no game window"
assert status_text(True, 99, None) == "strip not found"
assert status_text(True, 0.5, None) == "reading"
assert status_text(True, 0.5, "timed out") == "can't reach the server"

# With no such window it idles, says so, and stops when told.
b = Bridge({"server": "http://127.0.0.1:9", "token": "t", "window_title": "no window has this title 7f3a"},
           tempfile.mkdtemp())
assert b.status() == "no game window"
stop = threading.Event()
t = threading.Thread(target=b.run, args=(stop,))
t.start()
time.sleep(0.4)
assert b.status() == "no game window"
stop.set()
t.join(1)
assert not t.is_alive()
print("ok")
