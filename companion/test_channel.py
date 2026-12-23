"""Run: python test_channel.py  (plain asserts; a pretend server on 127.0.0.1)"""
import json
import logging
import os
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import actions
import channel

channel.RETRY = 0.3
channel.STATE_EVERY = 0.1


class Act(actions.Action):  # a pretend action: counts its runs, has a state the test can change
    stateful = True
    ran, on, fail = 0, False, None

    def run(self):
        if Act.fail:
            raise actions.ActionError(Act.fail)
        Act.ran += 1

    def state(self):
        return {"on": Act.on, "text": "x"}


class Server:
    def __init__(self, port=0):
        self.seen, self.hand_out, self.code, self.hold, self.raw = [], [], 200, 20, None
        self.paths, self.notes = [], None  # every request's path; the panel's messages to hand a long poll
        outer = self

        class H(BaseHTTPRequestHandler):
            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                wait = "wait=0" not in self.path
                outer.seen.append((wait, body, self.headers["Authorization"]))
                outer.paths.append(self.path)
                presses = []
                if wait and outer.code == 200:
                    for _ in range(outer.hold):  # hold the long poll (2 s unless the test says longer)
                        if outer.hand_out:
                            presses, outer.hand_out = outer.hand_out, []
                            break
                        time.sleep(0.1)
                doc = {"presses": presses}
                if wait and outer.notes is not None:
                    doc["notes"] = outer.notes
                out = outer.raw or json.dumps(doc).encode()
                self.send_response(outer.code)
                self.send_header("Content-Length", str(len(out)))
                self.end_headers()
                self.wfile.write(out)

            def log_message(self, *a):
                pass
        self.httpd = ThreadingHTTPServer(("127.0.0.1", port), H)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()


def until(cond, secs=5):
    end = time.time() + secs
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.05)
    return False


srv = Server()
seen_path = os.path.join(tempfile.mkdtemp(), "messages_seen.txt")
ch = channel.Channel(f"http://127.0.0.1:{srv.port}", "tok", {"a": Act({"id": "a", "name": "A"})}, seen_path)
logged = []


class Catch(logging.Handler):
    def emit(self, record):
        logged.append((record.levelname, record.getMessage()))


logging.getLogger("message").addHandler(Catch())
logging.getLogger("message").setLevel(logging.INFO)
stop = threading.Event()
t = threading.Thread(target=ch.run, args=(stop,))
t.start()

assert until(lambda: ch.status() == "connected")
wait, body, auth = srv.seen[0] if srv.seen[0][0] else srv.seen[1]
assert auth == "Bearer tok" and body["actions"] == [{"id": "a", "name": "A", "type": "", "stateful": True, "icon": "launch"}]
assert until(lambda: any(b["states"] == {"a": {"on": False, "text": "x"}} for _, b, _ in srv.seen))

at = time.strftime("%H:%M", time.localtime(1797895222))            # the panel's messages go in the log, each once
srv.notes = [{"id": 5, "t": 1797895222, "src": "Weather", "msg": "Radar: Iowa State isn't answering. Now from NOAA MRMS.", "lvl": "warn"},
             {"id": 6, "t": 1797895222, "src": "Weather", "msg": "Radar: back on Iowa State.", "lvl": "info"}, "junk", {"id": "x"}]
assert until(lambda: len(logged) == 2), logged
assert logged == [("WARNING", at + " Weather: Radar: Iowa State isn't answering. Now from NOAA MRMS."),
                  ("INFO", at + " Weather: Radar: back on Iowa State.")]
assert open(seen_path).read() == "6" and any(p.endswith("wait=25&since=0") for p in srv.paths)
assert until(lambda: srv.paths[-1].endswith("since=6") and "wait=0" not in srv.paths[-1])   # the next poll asks past them
assert channel.Channel("http://127.0.0.1:1", "tok", {}, seen_path).seen == 6               # and so does the next start
time.sleep(2.5)                                                    # (another poll hands the same two again)
assert len(logged) == 2
srv.notes = None

srv.hand_out = [{"press": 7, "action": "a"}]                      # a press is run, its result sent at once
assert until(lambda: any({"press": 7, "ok": True, "error": ""} in b["results"] for w, b, _ in srv.seen if not w))
assert Act.ran == 1

Act.fail = "no such file"                                          # a failing action says why, and life goes on
srv.hand_out = [{"press": 8, "action": "a"}, {"press": 9, "action": "nope"}]
assert until(lambda: any({"press": 8, "ok": False, "error": "no such file"} in b["results"] for _, b, _ in srv.seen))
assert until(lambda: any({"press": 9, "ok": False, "error": "no such action"} in b["results"] for _, b, _ in srv.seen))
Act.fail = None

n = len(srv.seen)                                                  # a state change is sent without waiting
Act.on = True
assert until(lambda: any(b["states"]["a"]["on"] for w, b, _ in srv.seen[n:] if not w), 1.5)

srv.code = 401                                                     # the wrong token
assert until(lambda: ch.status() == "refused (check token)")
srv.code = 200
assert until(lambda: ch.status() == "connected")

port = srv.port                                                    # the server goes away and comes back
srv.stop()
assert until(lambda: ch.status() == "can't reach the server")
srv = Server(port)
assert until(lambda: ch.status() == "connected")
assert any(w and b["actions"] for w, b, _ in srv.seen)             # the catalogue again

for junk in (b"null", b'{"presses": 5}', b'{"presses": [{"press": 1, "action": []}]}', b"<html>"):
    srv.raw = junk                                                 # a server that answers nonsense: no thread dies
    assert until(lambda: ch.status() == "can't reach the server"), junk
    srv.raw = None
    assert until(lambda: ch.status() == "connected")
ran = Act.ran
srv.hand_out = [{"press": 20, "action": "a"}]
assert until(lambda: Act.ran == ran + 1)                           # and presses still run afterwards

stale = ch._run({"press": 30, "action": "a"}, 9.0)                 # a press that sat too long is refused, not run
assert stale == {"press": 30, "ok": False, "error": "too late"} and Act.ran == ran + 1

srv.hold = 200                                                     # the server holds the poll for 20 s:
time.sleep(1.5)                                                    # (let a poll that long begin)
began = time.time()                                                # stopping doesn't wait it out
stop.set()
t.join(4)
assert not t.is_alive() and time.time() - began < 4, time.time() - began
srv.stop()
print("ok")
