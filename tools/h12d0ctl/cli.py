"""h12d0: command-line control of the H12D0 lamp firmware (docs/lamp-firmware.md).

Examples:
    h12d0 provision                 # first-time setup over Bluetooth
    h12d0 status
    h12d0 load myprogram.lua
    h12d0 push level=0.3
    h12d0 params off_after_min=45
    h12d0 preview                   # replay the next sunrise in about a minute
    h12d0 logs -f
"""

import argparse
import datetime
import getpass
import os
import sys
import time

from . import sshkeys, wire
from .device import DEFAULT_PORT, Device, DeviceError, TcpStream, UnknownDevice, ble_stream
from .secure import HandshakeError, sas_colors
from .sun import crossing, next_sunrise
from .tzposix import local_zone_name, posix_tz

SIM_HOST, SIM_PORT, SIM_BLE_PORT = "127.0.0.1", 4242, 4243


def parse_value(s):
    low = s.lower()
    if low in ("true", "yes", "on"):
        return True
    if low in ("false", "no", "off"):
        return False
    if low in ("nil", "null", "none"):
        return None
    try:
        return int(s, 0)
    except ValueError:
        pass
    try:
        return float(s)
    except ValueError:
        return s


def parse_assignments(items):
    out = {}
    for item in items:
        if "=" not in item:
            raise SystemExit(f"expected name=value, got {item!r}")
        k, v = item.split("=", 1)
        out[k] = parse_value(v)
    return out


def known_for(args):
    path = None
    if args.sim:
        path = os.path.join(sshkeys.CONFIG_DIR, "known_devices.sim")
    return sshkeys.KnownDevices(path)


def connect(args):
    known = known_for(args)
    host, port = args.host, args.port
    if args.sim:
        host, port = host or SIM_HOST, SIM_PORT
    if not host and not args.ble:
        if not known.entries:
            raise SystemExit("no known devices; run `h12d0 provision` or pass --host")
        host = sorted(known.entries)[0] + ".local"
    try:
        return Device.connect(host, port, ble=args.ble, known=known,
                              accept_new=args.accept_new)
    except UnknownDevice as e:
        raise SystemExit(str(e))
    except HandshakeError as e:
        raise SystemExit(f"handshake failed: {e}")
    except OSError as e:
        raise SystemExit(f"can't reach {host or args.ble}: {e}")


def fmt_time(ms):
    if not ms:
        return "-"
    return datetime.datetime.fromtimestamp(ms / 1000).strftime("%Y-%m-%d %H:%M:%S")


def swatch(rgb, text):
    if not sys.stdout.isatty():
        return f"[{text}]"
    r, g, b = rgb
    return f"\x1b[48;2;{r};{g};{b}m    \x1b[0m {text}"


# ---- commands ----

def cmd_status(args):
    with connect(args) as d:
        s = d.status()
    print(f"{s['name']}  firmware {s['fw']}  ({'provisioned' if s['provisioned'] else 'setup mode'})")
    print(f"  time     {fmt_time(s['utc_ms']) if s['time_valid'] else 'not set'} (source: {s['time_source']})")
    print(f"  uptime   {s['uptime_ms'] / 1000:.0f} s")
    print(f"  wifi     {s['wifi']} {s['ip'] if s['wifi'] == 'connected' else ''} "
          f"{'rssi ' + str(s['rssi']) if s['wifi'] == 'connected' else ''}")
    if "phase" in s:
        print(f"  phase    {s['phase']}")
    prog = f"{s['program']}{' (built-in)' if s['builtin'] else ''}: {s['program_state']}"
    print(f"  program  {prog}{' [preview]' if s['preview'] else ''}")
    if s["program_error"]:
        print(f"  error    {s['program_error']}")
    print(f"  lua mem  {s['lua_mem']} bytes, {s['faults']} fault(s)")
    print(f"  output   max level {s['max_level']:.3f}"
          f"{', power limited x%.2f' % s['power_scale'] if s['power_scale'] < 1 else ''}")
    print(f"  you      {s['role']}")


def cmd_time(args):
    with connect(args) as d:
        if args.sync:
            d.set_time()
        s = d.status()
    print(f"device time {fmt_time(s['utc_ms']) if s['time_valid'] else 'not set'} ({s['time_source']})")


def cmd_load(args):
    with open(args.file, "rb") as f:
        src = f.read()
    name = args.name or os.path.splitext(os.path.basename(args.file))[0]
    with connect(args) as d:
        try:
            d.load_program(src, name)
        except DeviceError as e:
            raise SystemExit(f"not loaded: {e}")
        time.sleep(0.3)
        s = d.status()
    print(f"loaded {name} ({len(src)} bytes): {s['program_state']}")
    if s["program_error"]:
        print(f"error: {s['program_error']}")


def cmd_show(args):
    with connect(args) as d:
        name, src = d.get_program()
    sys.stdout.write(src if src.endswith("\n") else src + "\n")


def cmd_builtin(args):
    with connect(args) as d:
        d.use_builtin()
    print("running the built-in sunrise")


def cmd_restart(args):
    with connect(args) as d:
        d.restart()


def cmd_schema(args):
    with connect(args) as d:
        s = d.schema()
        params, inputs = d.params(), d.inputs()
    for title, specs, values in (("params", s["params"], params), ("inputs", s["inputs"], inputs)):
        print(f"{title}:")
        for k, spec in specs.items():
            print(f"  {k:<18} = {values.get(k)!r:<10} ({spec})")
        if not specs:
            print("  (none)")


def cmd_params(args):
    with connect(args) as d:
        if args.assign:
            d.set_params(**parse_assignments(args.assign))
        for k, v in d.params().items():
            print(f"{k} = {v!r}")


def cmd_inputs(args):
    with connect(args) as d:
        for k, v in d.inputs().items():
            print(f"{k} = {v!r}")


def cmd_push(args):
    with connect(args) as d:
        d.push(**parse_assignments(args.assign))


def cmd_logs(args):
    with connect(args) as d:
        since = 0
        while True:
            for seq, utc, text in d.logs(since):
                since = seq
                print(f"{fmt_time(utc) if utc else '(no time)':<19}  {text}")
            if not args.follow:
                return
            time.sleep(1.0)


def load_key_arg(spec):
    """FILE[:role] -> (pub, role, comment)."""
    path, _, role = spec.partition(":")
    role = role or "admin"
    if role not in wire.ROLE_IDS:
        raise SystemExit(f"role must be admin or input, not {role!r}")
    pub, comment = sshkeys.load_public(path)
    return pub, role, comment or os.path.basename(path)


def cmd_keys(args):
    if args.action != "list" and not args.file:
        raise SystemExit("provide a .pub file, or a fingerprint for removal")
    with connect(args) as d:
        if args.action == "add":
            pub, role, comment = load_key_arg(f"{args.file}:{args.role}")
            d.add_key(pub, role, comment)
        elif args.action == "rm":
            target = args.file
            pub = None
            if target.endswith(".pub"):
                pub = sshkeys.load_public(target)[0]
            else:
                for _, k, _ in d.keys():
                    if sshkeys.fingerprint(k) == target:
                        pub = k
            if pub is None:
                raise SystemExit("no such key")
            d.remove_key(pub)
        for role, pub, comment in d.keys():
            me = " (you)" if pub == d.session.signer.public else ""
            print(f"{role:<6} {sshkeys.fingerprint(pub)}  {comment}{me}")


def cmd_settings(args):
    with connect(args) as d:
        if args.assign:
            d.set_settings(**parse_assignments(args.assign))
        for k, v in d.settings().items():
            print(f"{k} = {v!r}")


def cmd_wifi(args):
    psk = args.psk if args.psk is not None else (getpass.getpass(f"Password for {args.ssid}: ") if args.ssid else "")
    with connect(args) as d:
        d.set_wifi(args.ssid, psk)
    print("sent; the lamp switches networks and keeps the old one if the new one fails within a minute")


def cmd_wifi_retry(args):
    with connect(args) as d:
        d.retry_wifi()
    print("rejoining the saved Wi-Fi network")


def cmd_preview(args):
    with connect(args) as d:
        if args.stop:
            d.preview_stop()
            print("preview stopped")
            return
        now = int(time.time() * 1000)
        if args.start:
            hh, mm = (int(x) for x in args.start.split(":"))
            day = datetime.date.fromisoformat(args.date) if args.date else datetime.date.today()
            start = datetime.datetime.combine(day, datetime.time(hh, mm))
            if not args.date and start.timestamp() * 1000 < now:
                start += datetime.timedelta(days=1)
            start_ms = int(start.timestamp() * 1000)
            duration = args.duration or 3 * 3600
        else:
            st = d.settings()
            if st.get("lat") is None:
                raise SystemExit("the lamp has no location; pass --start HH:MM or set lat/lon")
            rise = next_sunrise(st["lat"], st["lon"], now)
            dawn = crossing(st["lat"], st["lon"], rise, -15.0, True) or rise - 90 * 60000
            start_ms = dawn
            duration = args.duration or int((rise - dawn) / 1000 + 100 * 60)
        d.preview(start_ms, args.speed, duration)
    print(f"previewing from {fmt_time(start_ms)} at {args.speed:g}x: "
          f"{duration / 3600:.1f} h of program time in {duration / args.speed:.0f} s")


def cmd_known(args):
    known = known_for(args)
    for name, pub in sorted(known.entries.items()):
        print(f"{name:<20} {sshkeys.fingerprint(pub)}")


def prompt(text, default=None):
    suffix = f" [{default}]" if default not in (None, "") else ""
    v = input(f"{text}{suffix}: ").strip()
    return v or (default if default is not None else "")


def cmd_provision(args):
    signer = sshkeys.load_signer()
    print(f"enrolling key {sshkeys.fingerprint(signer.public)} ({signer.comment})")
    if args.sim:
        stream = TcpStream(SIM_HOST, SIM_BLE_PORT)
    else:
        print(f"scanning for {args.setup_name!r} over Bluetooth...")
        stream = ble_stream(args.setup_name)
    try:
        d = Device.enroll(stream, signer)
    except HandshakeError as e:
        stream.close()
        raise SystemExit(f"enrollment refused: {e}")
    with d:
        print("\nThe lamp's outer ring now shows five colours. Starting at the top and going clockwise:")
        for _, (name, rgb) in enumerate(sas_colors(d.session.sas)):
            print("  " + swatch(rgb, name))
        if not args.yes:
            if input("\nDo they match? [y/N] ").strip().lower() not in ("y", "yes"):
                raise SystemExit("aborted: the colours don't match, so this connection may be intercepted")
        info = d.prov_info()
        print(f"\nfirmware {info['fw']}")

        name = args.name or (info["name"] if args.yes else prompt("Lamp name", info["name"]))
        ssid = args.ssid if args.ssid is not None else ("" if args.no_wifi or args.yes else
                                                        prompt("Wi-Fi network (blank for Bluetooth only)", ""))
        psk = ""
        if ssid:
            psk = args.psk if args.psk is not None else os.environ.get("H12D0_PSK")
            if psk is None:
                psk = getpass.getpass(f"Password for {ssid} (blank if open): ")
        lat, lon = args.lat, args.lon
        if lat is None and not args.yes:
            loc = prompt("Location as lat,lon in degrees (blank to skip)", "")
            if loc:
                lat, lon = (float(x) for x in loc.replace(" ", "").split(","))
        tz = args.tz or posix_tz()
        if not args.tz and not args.yes:
            tz = prompt(f"Time zone ({local_zone_name()})", tz)

        for spec in args.key or []:
            pub, role, comment = load_key_arg(spec)
            d.prov_key(pub, role, comment)
            print(f"  + {role} key {sshkeys.fingerprint(pub)} {comment}")

        settings = {"name": name, "time_ms": int(time.time() * 1000)}
        if tz:
            settings["tz"] = tz
        if lat is not None:
            settings["lat"], settings["lon"] = float(lat), float(lon)
        if ssid:
            settings["ssid"], settings["psk"] = ssid, psk
        d.prov_apply(**settings)
        while True:
            event, text = d.next_event(timeout=60)
            if event == "joining":
                print(f"joining {text}...")
            elif event == "connected":
                print(f"connected, address {text}")
            elif event == "failed":
                raise SystemExit(f"setup failed: {text}. The lamp is still in setup mode; try again.")
            elif event == "done":
                break
        known = known_for(args)
        known.add(text, d.session.device_pub)
    print(f"\nProvisioned {text} ({sshkeys.fingerprint(d.session.device_pub)}).")
    if ssid:
        print(f"Reach it at {text}.local, e.g. `h12d0 --host {text}.local status`.")
    else:
        print(f"It has no Wi-Fi; use `h12d0 --ble {text} status`.")


def main(argv=None):
    ap = argparse.ArgumentParser(prog="h12d0", description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__.split("\n\n", 1)[1])
    ap.add_argument("--host", help="lamp address (default: the first known device, as NAME.local)")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--ble", metavar="NAME", help="connect over Bluetooth to the lamp advertising NAME")
    ap.add_argument("--sim", action="store_true", help="talk to the host simulator (build/host/lamp-sim)")
    ap.add_argument("--accept-new", action="store_true", help="trust and remember an unknown lamp identity")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("provision", help="first-time setup over Bluetooth")
    p.add_argument("--setup-name", default="H12D0-setup")
    p.add_argument("--name")
    p.add_argument("--ssid")
    p.add_argument("--psk", help="Wi-Fi password (default: prompt, or $H12D0_PSK)")
    p.add_argument("--no-wifi", action="store_true")
    p.add_argument("--lat", type=float)
    p.add_argument("--lon", type=float)
    p.add_argument("--tz", help="POSIX TZ string (default: this computer's zone)")
    p.add_argument("--key", action="append", metavar="FILE[:ROLE]", help="also authorize this public key")
    p.add_argument("--yes", action="store_true", help="no prompts; skip the colour check (testing only)")
    p.set_defaults(fn=cmd_provision)

    sub.add_parser("status").set_defaults(fn=cmd_status)
    p = sub.add_parser("time", help="show the lamp's clock, or set it from this computer")
    p.add_argument("sync", nargs="?", choices=["sync"])
    p.set_defaults(fn=cmd_time)
    p = sub.add_parser("load", help="upload and run a lighting program")
    p.add_argument("file")
    p.add_argument("--name")
    p.set_defaults(fn=cmd_load)
    sub.add_parser("show", help="print the running program's source").set_defaults(fn=cmd_show)
    sub.add_parser("builtin", help="go back to the built-in sunrise").set_defaults(fn=cmd_builtin)
    sub.add_parser("restart", help="restart the program").set_defaults(fn=cmd_restart)
    sub.add_parser("schema", help="the program's params and inputs").set_defaults(fn=cmd_schema)
    p = sub.add_parser("params", help="show or set (name=value) the program's params")
    p.add_argument("assign", nargs="*")
    p.set_defaults(fn=cmd_params)
    sub.add_parser("inputs", help="current mailbox values").set_defaults(fn=cmd_inputs)
    p = sub.add_parser("push", help="push values (name=value) to the program's mailboxes")
    p.add_argument("assign", nargs="+")
    p.set_defaults(fn=cmd_push)
    p = sub.add_parser("logs")
    p.add_argument("-f", "--follow", action="store_true")
    p.set_defaults(fn=cmd_logs)
    p = sub.add_parser("keys", help="list, add or remove authorized keys")
    p.add_argument("action", nargs="?", choices=["list", "add", "rm"], default="list")
    p.add_argument("file", nargs="?", help="public key file (add/rm) or fingerprint (rm)")
    p.add_argument("--role", default="admin", choices=["admin", "input"])
    p.set_defaults(fn=cmd_keys)
    p = sub.add_parser("settings", help="show or set (name=value): name lat lon tz max_level ble_always")
    p.add_argument("assign", nargs="*")
    p.set_defaults(fn=cmd_settings)
    p = sub.add_parser("wifi", help="move the lamp to another network ('' to leave Wi-Fi)")
    p.add_argument("ssid")
    p.add_argument("--psk")
    p.set_defaults(fn=cmd_wifi)
    sub.add_parser("wifi-retry", help="rejoin the saved Wi-Fi network").set_defaults(fn=cmd_wifi_retry)
    p = sub.add_parser("preview", help="run the program on a fast virtual clock")
    p.add_argument("--start", metavar="HH:MM", help="local start time (default: before the next sunrise)")
    p.add_argument("--date", metavar="YYYY-MM-DD")
    p.add_argument("--speed", type=float, default=120.0)
    p.add_argument("--duration", type=int, help="program seconds to run")
    p.add_argument("--stop", action="store_true")
    p.set_defaults(fn=cmd_preview)
    sub.add_parser("known", help="lamps this computer trusts").set_defaults(fn=cmd_known)

    args = ap.parse_args(argv)
    try:
        args.fn(args)
    except (DeviceError, sshkeys.LampKeyError) as e:
        raise SystemExit(f"error: {e}")
    except (TimeoutError, ConnectionError) as e:
        raise SystemExit(f"error: {e}")
    except KeyboardInterrupt:
        raise SystemExit(130)


if __name__ == "__main__":
    main()
