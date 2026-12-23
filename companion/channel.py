"""The Companion's line to the Deskpanel server: it tells the server which actions this PC offers and how things
stand (mic muted, what's playing), and collects the presses of the panel's buttons. The same line brings the
panel's messages (a service down, the radar on another source, a note from a script), which go in the log.

The PC opens no port: one request waits on the server (a long poll) and is answered when a button is pressed.
One worker thread runs every action and reads every state, and sends each result at once.
"""
import ctypes
import http.client
import json
import logging
import queue
import socket
import threading
import time
from urllib.parse import urlsplit

import actions

log = logging.getLogger("channel")
messages = logging.getLogger("message")  # the panel's messages, as the log shows them
WAIT = 25         # seconds the server may hold the long poll (its own cap)
RETRY = 5         # seconds between tries while the server can't be reached
STATE_EVERY = 1   # seconds between looks at the stateful actions
FRESH = 8         # seconds: the server gives up on a press after this, so an older one is never run


class Channel:
    def __init__(self, server: str, token: str, acts: dict, seen_path: str | None = None):
        self.seen_path, self.seen = seen_path, 0  # the newest message already in the log: kept, so a restart repeats none
        try:
            with open(seen_path, encoding="utf-8") as f:
                self.seen = int(f.read())
        except (OSError, ValueError, TypeError):
            pass  # no file yet (or none wanted): the server's whole short history is logged once
        self.url, self.token, self.acts = urlsplit(server.rstrip("/") + "/api/v1/companion/sync"), token, acts
        self.catalogue = actions.catalogue(acts)
        self.states: dict = {}          # swapped whole by the worker
        self.presses: queue.Queue = queue.Queue()
        self._status = "connecting"
        self._poll = None               # the long poll's connection, closed to stop it

    def status(self) -> str:
        return self._status

    def _sync(self, wait: int, results: list, timeout: float, states: dict | None = None) -> list:
        cls = http.client.HTTPSConnection if self.url.scheme == "https" else http.client.HTTPConnection
        conn = cls(self.url.netloc, timeout=timeout)
        if wait:
            self._poll = conn
        try:
            conn.request("POST", f"{self.url.path}?wait={wait}" + (f"&since={self.seen}" if wait else ""),
                         json.dumps({"actions": self.catalogue, "states": self.states if states is None else states,
                                     "results": results}),
                         {"Authorization": "Bearer " + self.token, "Content-Type": "application/json"})
            res = conn.getresponse()
            body = res.read(65536)
        finally:
            try:
                conn.close()
            except OSError:
                pass  # stop already closed it under us
        if res.status != 200:
            raise http.client.HTTPException(res.status)
        doc = json.loads(body)
        presses = doc.get("presses", []) if isinstance(doc, dict) else None
        if not isinstance(presses, list) or not all(
                isinstance(p, dict) and isinstance(p.get("action"), str) and isinstance(p.get("press"), int)
                for p in presses):
            raise ValueError("not the server's answer")
        if wait:
            self._messages(doc.get("notes"))
        return presses

    def _messages(self, notes) -> None:
        """Put the panel's new messages in the log. (An older server sends none.)"""
        for n in notes if isinstance(notes, list) else []:
            if not isinstance(n, dict) or not isinstance(n.get("id"), int) or n["id"] <= self.seen:
                continue
            self.seen = n["id"]
            when = time.strftime("%H:%M", time.localtime(n["t"])) if isinstance(n.get("t"), int) else "?"
            messages.log(logging.INFO if n.get("lvl") == "info" else logging.WARNING, "%s %s: %s", when,
                         str(n.get("src", ""))[:40], str(n.get("msg", ""))[:200])
            if self.seen_path:
                try:
                    with open(self.seen_path, "w", encoding="utf-8") as f:
                        f.write(str(self.seen))
                except OSError as e:
                    log.warning("can't keep %s: %s", self.seen_path, e)

    def run(self, stop: threading.Event) -> None:
        worker = threading.Thread(target=self._work, args=(stop,), daemon=True)
        worker.start()
        while not stop.is_set():
            try:
                began = time.monotonic()
                presses = self._sync(WAIT, [], WAIT + 10)
                if time.monotonic() - began <= WAIT + 3:  # an answer that crawled in (the PC slept): too old to run
                    for press in presses:
                        self.presses.put((time.monotonic(), press))
                if self._status != "connected":
                    log.info("connected to the server")
                self._status = "connected"
            except (OSError, ValueError, http.client.HTTPException) as e:
                if stop.is_set():
                    break
                refused = isinstance(e, http.client.HTTPException) and e.args and e.args[0] in (401, 403)
                status = "refused (check token)" if refused else "can't reach the server"
                if status != self._status:
                    log.warning("%s: %s", status, e)
                self._status = status
                stop.wait(RETRY)
        worker.join(3)

    def _work(self, stop: threading.Event) -> None:
        """The one thread that runs actions and reads states: Core Audio's COM objects live here."""
        ctypes.windll.ole32.CoInitializeEx(None, 2)  # apartment-threaded, as comtypes expects
        results = []  # kept until the server has them
        while not stop.is_set():
            try:
                at, press = self.presses.get(timeout=STATE_EVERY)
                results.append(self._run(press, time.monotonic() - at))
            except queue.Empty:
                pass
            states = {}
            for act in self.acts.values():
                if act.stateful:
                    try:
                        state = act.state()
                    except Exception:  # one action's trouble is not the others'
                        log.exception("%s: state", act.id)
                        state = None
                    if state:
                        states[act.id] = state
            if results or states != self.states:
                try:
                    self._sync(0, results, 5, states)
                    self.states, results = states, []
                except (OSError, ValueError, http.client.HTTPException) as e:  # tried again on the next look
                    log.warning("couldn't send %s: %s", "a press's result" if results else "a state", e)
                    results = results[-8:]
        sock = getattr(self._poll, "sock", None)
        if sock:  # the long poll gives up now, not in 25 s. (conn.close() wouldn't wake it: the response holds the socket)
            try:
                socket.close(sock.detach())
            except OSError:
                pass

    def _run(self, press: dict, age: float) -> dict:
        try:
            act = self.acts.get(press["action"])
            if age > FRESH:
                raise actions.ActionError("too late")
            if act is None:
                raise actions.ActionError("no such action")
            act.run()
            log.info("%s: done", act.id)
            return {"press": press.get("press"), "ok": True, "error": ""}
        except Exception as e:  # ActionError, or a bug in an action: the panel hears either way
            if not isinstance(e, actions.ActionError):
                log.exception("%s", press.get("action"))
            log.info("%s: %s", press.get("action"), e)
            return {"press": press.get("press"), "ok": False, "error": str(e) or type(e).__name__}
