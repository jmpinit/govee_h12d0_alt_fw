#!/usr/bin/env python3
"""Home web app for the lamp (docs/home-app.md).

Serves a control page on the local network and pushes the result to the
lamp's `home` program (lua/home) as mailbox values. The server holds the
state, saves it, shares it between every open page, and pushes it again if
the lamp restarts (mailboxes reset to their defaults on a restart).

    homeapp/server.py                         # lamp.local, http://0.0.0.0:8770/
    homeapp/server.py --lamp 192.0.2.10 --port 8770
    homeapp/server.py --sim                   # the host simulator on 127.0.0.1:4242

An input-role key is enough: it can push mailboxes and read status, nothing
else. The server loads the dedicated homeapp_ed25519 key from the lamp
configuration directory.

JSON API, for scripts and shortcuts:
    GET  /api/state                          state and lamp status
    POST /api/set   {"changes": {...}, "fade": 1.0}
"""

import argparse
import asyncio
import json
import logging
import math
import os
import pathlib
import socket
import sys
import threading
import time

from aiohttp import WSMsgType, web

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(HERE))
from h12d0ctl.device import DEFAULT_PORT, Device, DeviceError, UnknownDevice  # noqa: E402
from h12d0ctl.secure import HandshakeError  # noqa: E402
from h12d0ctl.sshkeys import CONFIG_DIR, KnownDevices, LampKeyError, load_signer  # noqa: E402

import scene  # noqa: E402

log = logging.getLogger("homeapp")

POLL_S = 5.0            # status and mailbox check
MIN_PUSH_GAP_S = 0.04   # between pushes while dragging
PROGRAM_HINT = "make -C lua push"


def _same(a, b):
    if isinstance(a, float) or isinstance(b, float):
        try:
            return math.isclose(float(a), float(b), rel_tol=1e-5, abs_tol=1e-6)
        except (TypeError, ValueError):
            return False
    return a == b


class LampLink(threading.Thread):
    """Keeps one session to the lamp and the home program's mailboxes in step
    with `desired`. Status changes go to on_status(dict) from this thread."""

    def __init__(self, host, port, signer, known, on_status):
        super().__init__(daemon=True, name="lamp-link")
        self.host, self.port, self.signer, self.known = host, port, signer, known
        self.on_status = on_status
        self.cv = threading.Condition()
        self.desired = None
        self.pushed = {}        # what the lamp's mailboxes hold, as far as we know
        self.dev = None
        self.status = {"online": False, "message": "connecting"}
        self.next_poll = 0.0
        self.stop = False

    def update(self, mailboxes):
        with self.cv:
            self.desired = dict(mailboxes)
            self.cv.notify()

    def _publish(self, **fields):
        if "sunrise_demo_active" in fields:
            active = fields["sunrise_demo_active"]
            if active != self.status.get("sunrise_demo_active"):
                fields["sunrise_demo_started"] = time.time() if active else None
        self.status = {**self.status, **fields}
        self.on_status(dict(self.status))

    def _diff(self):
        if self.desired is None:
            return {}
        diff = {k: v for k, v in self.desired.items() if k not in self.pushed or not _same(self.pushed[k], v)}
        if not self.status.get("sunrise_demo_supported"):
            diff.pop("sunrise_demo", None)
            diff.pop("demo_speed", None)
        if diff and "fade" not in diff and "fade" in self.desired:
            diff["fade"] = self.desired["fade"]     # a change takes the fade that came with it
        return diff

    def _connect(self):
        dev = Device.connect(self.host, self.port, signer=self.signer, known=self.known, timeout=6.0)
        self.dev = dev
        self.pushed = {}
        self._poll()

    def _poll(self):
        s = self.dev.status()
        schema = self.dev.schema()["inputs"]
        compatible = all(k in schema for k in ("override", "map", "pal1", "effect"))
        current = {}
        if compatible:
            current = self.dev.inputs()
            # Anything that differs (a restart, or another client) gets pushed again.
            self.pushed = {k: current[k] for k in (self.desired or {}) if k in current}
        message = "ok" if compatible else (
            f"the lamp is running '{s.get('program')}', not the home program; run `{PROGRAM_HINT}`")
        self._publish(online=True, compatible=compatible, sunrise_demo_supported=all(k in schema for k in ("sunrise_demo", "demo_speed")),
                      sunrise_demo_active=bool(current.get("override") and current.get("sunrise_demo")),
                      message=message, seen=time.time(),
                      **{k: s.get(k) for k in ("name", "fw", "phase", "wifi", "rssi", "program", "program_state",
                                               "program_error", "max_level", "power_scale", "time_valid",
                                               "builtin", "faults")})
        self.next_poll = time.monotonic() + POLL_S

    def _drop(self, why):
        if self.dev:
            try:
                self.dev.close()
            except Exception:
                pass
        self.dev = None
        self._publish(online=False, message=why)

    def run(self):
        backoff = 1.0
        while not self.stop:
            if self.dev is None:
                try:
                    self._connect()
                    log.info("connected to %s (%s)", self.host, self.status.get("name"))
                    backoff = 1.0
                except (OSError, TimeoutError, ConnectionError, HandshakeError, DeviceError) as e:
                    self._drop(f"can't reach the lamp at {self.host}: {e}")
                    time.sleep(backoff)
                    backoff = min(backoff * 2, 30.0)
                    continue
                except UnknownDevice as e:
                    self._drop(str(e))
                    time.sleep(30)
                    continue
            with self.cv:
                while not self.stop and not (self.status.get("compatible") and self._diff()):
                    wait = self.next_poll - time.monotonic()
                    if wait <= 0:
                        break
                    self.cv.wait(wait)
                diff = self._diff() if self.status.get("compatible") else {}
            try:
                if diff:
                    self.dev.push(**diff)
                    self.pushed.update(diff)
                    if "sunrise_demo" in diff or "override" in diff:
                        self._publish(sunrise_demo_active=bool(self.pushed.get("override") and
                                                               self.pushed.get("sunrise_demo")))
                    time.sleep(MIN_PUSH_GAP_S)
                if time.monotonic() >= self.next_poll:
                    self._poll()
            except DeviceError as e:
                log.warning("lamp refused %s: %s", sorted(diff), e)
                self._publish(message=f"the lamp refused a change: {e}")
                self.pushed.update(diff)        # don't retry the same bad values in a loop
            except (OSError, TimeoutError, ConnectionError) as e:
                log.info("lost the lamp: %s", e)
                self._drop(f"lost the lamp: {e}")


class App:
    def __init__(self, args):
        signer = load_signer(homeapp=True)
        self.state_path = pathlib.Path(args.state)
        self.state = scene.load(self._read_state())
        self.fade = self.state["transition"]
        self.clients = {}
        self.loop = None
        self.save_handle = None
        log.info("lamp key %s", signer.comment)
        known = KnownDevices(os.path.join(CONFIG_DIR, "known_devices.sim") if args.sim else None)
        host = "127.0.0.1" if args.sim else args.lamp
        self.link = LampLink(host, args.lamp_port, signer, known, self._on_lamp_status)
        self.link.update(scene.mailboxes(self.state, self.fade))

    def _read_state(self):
        try:
            return json.loads(self.state_path.read_text())
        except (OSError, ValueError):
            return None

    def _save(self):
        self.save_handle = None
        tmp = self.state_path.with_suffix(".tmp")
        self.state_path.parent.mkdir(parents=True, exist_ok=True)
        tmp.write_text(json.dumps({k: v for k, v in self.state.items() if k != "sunrise_demo"}))
        os.replace(tmp, self.state_path)

    def _on_lamp_status(self, status):
        if self.loop:
            self.loop.call_soon_threadsafe(self._broadcast, {"type": "lamp", "lamp": status})

    def _broadcast(self, msg, skip=None):
        data = json.dumps(msg)
        for ws in list(self.clients):
            if ws is not skip and not ws.closed:
                asyncio.ensure_future(ws.send_str(data))

    def snapshot(self):
        return {"state": self.state, "lamp": self.link.status,
                "sections": [{"key": k, "label": label, "zones": list(ids)} for k, label, ids in scene.SECTIONS],
                "effects": list(scene.EFFECTS)}

    def apply(self, changes, fade=None, source=None):
        changes = scene.validate(changes)
        if changes.get("override") is False:
            changes["sunrise_demo"] = False
        elif "override" in changes or "power" in changes:
            changes.setdefault("sunrise_demo", False)
        if changes.get("sunrise_demo") and not (self.link.status.get("online") and
                                                self.link.status.get("sunrise_demo_supported")):
            raise ValueError("sunrise demo requires the updated home program on a connected lamp")
        self.state.update(changes)
        f = fade if isinstance(fade, (int, float)) and not isinstance(fade, bool) else self.state["transition"]
        self.link.update(scene.mailboxes(self.state, f))
        self._broadcast({"type": "state", "changes": changes}, skip=source)
        if self.save_handle is None:
            self.save_handle = self.loop.call_later(1.0, self._save)

    # ---- HTTP ----

    async def index(self, request):
        return web.FileResponse(HERE / "static" / "index.html")

    async def layout(self, request):
        return web.FileResponse(ROOT / "hardware" / "layout.json")

    async def api_state(self, request):
        return web.json_response(self.snapshot())

    async def api_set(self, request):
        try:
            body = await request.json()
            self.apply(body.get("changes", {}), body.get("fade"))
        except (ValueError, AttributeError) as e:
            return web.json_response({"error": str(e)}, status=400)
        return web.json_response(self.snapshot())

    async def websocket(self, request):
        ws = web.WebSocketResponse(heartbeat=20)
        await ws.prepare(request)
        self.clients[ws] = request.remote
        await ws.send_str(json.dumps({"type": "hello", **self.snapshot()}))
        try:
            async for msg in ws:
                if msg.type != WSMsgType.TEXT:
                    continue
                try:
                    m = json.loads(msg.data)
                    if m.get("type") == "set":
                        self.apply(m.get("changes", {}), m.get("fade"), source=ws)
                except (ValueError, AttributeError) as e:
                    await ws.send_str(json.dumps({"type": "error", "error": str(e)}))
                    await ws.send_str(json.dumps({"type": "hello", **self.snapshot()}))
        finally:
            self.clients.pop(ws, None)
        return ws

    async def on_startup(self, app):
        self.loop = asyncio.get_running_loop()
        self.link.start()

    async def on_shutdown(self, app):
        if self.save_handle:
            self.save_handle.cancel()
            self._save()
        for ws in list(self.clients):
            await ws.close()


def lan_addresses():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("192.0.2.1", 9))         # no packets: just picks the outgoing interface
        return [s.getsockname()[0]]
    except OSError:
        return []


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog=__doc__.split("\n\n", 1)[1])
    ap.add_argument("--lamp", default="lamp.local", help="lamp address (default lamp.local)")
    ap.add_argument("--lamp-port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--sim", action="store_true", help="use the host simulator on 127.0.0.1")
    ap.add_argument("--bind", default="0.0.0.0", help="address to serve on (default: all, for the LAN)")
    ap.add_argument("--port", type=int, default=8770)
    ap.add_argument("--state", default=os.path.join(CONFIG_DIR, "homeapp-state.json"),
                    help="where the app keeps its state (default: %(default)s)")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(name)s %(message)s")
    logging.getLogger("aiohttp.access").setLevel(logging.WARNING)

    try:
        app = App(args)
    except LampKeyError as e:
        raise SystemExit(f"error: {e}") from None
    web_app = web.Application()
    web_app.add_routes([
        web.get("/", app.index),
        web.get("/layout.json", app.layout),
        web.get("/ws", app.websocket),
        web.get("/api/state", app.api_state),
        web.post("/api/set", app.api_set),
        web.static("/static", HERE / "static"),
    ])
    web_app.on_startup.append(app.on_startup)
    web_app.on_shutdown.append(app.on_shutdown)
    urls = [f"http://{a}:{args.port}/" for a in (lan_addresses() if args.bind == "0.0.0.0" else [args.bind])]
    log.info("serving on %s", ", ".join(urls) or args.bind)
    web.run_app(web_app, host=args.bind, port=args.port, print=None)


if __name__ == "__main__":
    main()
