"""RIKA DOMO stove simulator: plays the stove side of the stick protocol over a COM port.

Behavioural model of the stove side (stove software 2.29), written for interoperability testing:
  * intake: ONE byte per handler call ("tick"); a message is processed 100 idle ticks after
    the last byte; the receive ring holds at most 2047 unread bytes
  * the stove parses a C buffer: strstr() stops at the first NUL and strtok() writes NULs,
    so only one command of a merged buffer is executed (TRANSFER_COMPLETED > GET_REVISION >
    GET_CONTROLS > GET_SENSORS)
  * control/sensor tables with value/old per entry, pending-post flags, new revision,
    "REVISION DELETED", refresh-all, priority counter, apply by position with the stove's
    value conversions
  * device status: version message, GET_CDCDEVICE_STATUS, POST_CDCDEVICE_STATUS reply
    including the hex-encoded SSID
It reports VIOLATIONS for everything that would go wrong or corrupt memory on the real stove.

Usage:  py tools/stove_sim.py COM5 [--seconds 180] [--tick-ms 1.0] [--wifi sim_wifi.json]
        [--set-onoff-at S] [--restart-at S] [--request-scan-at S] [--no-reset]
sim_wifi.json (optional, written by you; the key is never printed): {"ssid": "...", "key": "..."}
"""
import argparse
import collections
import json
import re
import sys
import time

import serial

TICK_IDLE = 100
RING_MAX = 2047
BUF_MAX = 0x800
NAME_SLOT = 32
KEYWORDS = ["GET_CDCDEVICE_VERSION", "POST_CDCDEVICE_STATUS", "GET_CDCDEVICE_STATUS",
            "GET_NETWORKS", "TRANSFER_COMPLETED", "GET_REVISION", "GET_CONTROLS", "GET_SENSORS"]

# CDC status struct fields (name, offset, type 0=u8 1=string 2=u16)
CDC_FIELDS = [
    ("monitoring", 0x00, 0), ("on_off", 0x01, 0), ("scan_command", 0x02, 0),
    ("init_command", 0x03, 0), ("initialised", 0x04, 0), ("symbol", 0x05, 0),
    ("error", 0x06, 2), ("bl_version", 0x08, 2), ("app_version", 0x0a, 2),
    ("app_revision", 0x0c, 2), ("spwf_version", 0x0e, 2), ("rssi", 0x10, 0),
    ("id", 0x11, 1), ("token", 0x21, 1), ("protocol", 0x31, 1), ("ssid", 0x35, 1),
    ("wpa2", 0x74, 1), ("ip", 0xf3, 1), ("mac", 0x103, 1), ("update_dialogue", 0x123, 0),
    ("ota_update_revision", 0x124, 2), ("ota_update_progress", 0x126, 0),
    ("ota_update_error", 0x127, 0), ("end", 0x128, 0),
]
CDC_TYPE = {f[0]: f[2] for f in CDC_FIELDS}

# control position -> conversion between table value and stove-internal field
#   u8: apply v&0xff, fill byte      s8: apply v&0xff, fill signed byte
#   d10: apply (v/10)&0xff, fill byte*10   s10: apply (char)(v/10), fill signed*10
#   i32: copy        c180/c0: fill constant, not applied
CONV = {1: "u8", 2: "u8", 3: "u8", 4: "d10", 5: "c180", 6: "c0", 21: "u8", 22: "d10",
        23: "u8", 24: "u8", 25: "s8", 26: "u8", 27: "u8", 28: "s8", 29: "u8", 30: "s10",
        31: "s8", 32: "s8"}
for _p in list(range(7, 21)) + list(range(33, 38)):
    CONV[_p] = "i32"

PRIO1_SENSORS = [0, 3, 4, 5, 6, 31, 32, 77]


def c_div(a, b):
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b > 0) else -q


def atoi(s):
    if s is None:
        return None
    m = re.match(r"\s*([+-]?\d+)", s)
    return int(m.group(1)) if m else 0


def signed8(b):
    b &= 0xff
    return b - 256 if b > 127 else b


def shorten(t, n=220):
    t = t.replace("\r", "\\r").replace("\n", "\\n")
    return t[:n] + ("..." if len(t) > n else "")


def show(prefix, msg):
    if msg.startswith("POST_CDCDEVICE_STATUS=0;"):
        print(prefix, f"POST_CDCDEVICE_STATUS=0; ({len(msg)} bytes, contents not shown)")
    else:
        print(prefix, shorten(msg))


class CBuf:
    """C string buffer with strstr/strtok semantics (NUL-terminated, modified in place)."""

    def __init__(self, data):
        self.b = bytearray(data) + b"\0"
        self.pos = None

    def end(self):
        return self.b.index(0)

    def strstr(self, kw):
        i = self.b.find(kw.encode(), 0, self.end())
        return None if i < 0 else i

    def strtok(self, start, delims):
        d = delims.encode()
        p = start if start is not None else self.pos
        if p is None:
            return None
        b = self.b
        while b[p] != 0 and b[p] in d:
            p += 1
        if b[p] == 0:
            self.pos = p
            return None
        s = p
        while b[p] != 0 and b[p] not in d:
            p += 1
        if b[p] != 0:
            b[p] = 0
            p += 1
        self.pos = p
        return bytes(b[s:b.index(0, s)]).decode("latin1")

    def cstr_from(self, p):
        return bytes(self.b[p:self.b.index(0, p)]).decode("latin1")


class Stove:
    def __init__(self, wifi, verbose=False):
        self.wifi = wifi
        self.verbose = verbose
        self.violations = []
        self.applied = []
        self.outbox = []
        self.posts = collections.Counter()
        self.version_ok = None
        self.ring = collections.deque()
        self.buf = bytearray()
        self.idle = 0
        self.tick_no = 0
        # stove-internal fields per control position (survive a reboot: stove settings)
        self.field = {1: 0, 2: 1, 3: 60, 4: 22, 21: 0, 22: 16, 23: 1, 24: 2, 25: 0, 26: 1,
                      27: 2, 28: 0, 29: 1, 30: 5, 31: 0, 32: 0}
        for p in list(range(7, 21)) + list(range(33, 38)):
            self.field[p] = 0
        self.f95 = 0  # scan requested on the display
        self.reboot()

    def reboot(self):
        self.cdc_device = 0
        self.cdc = {f[0]: (0 if f[2] != 1 else "") for f in CDC_FIELDS}
        self.tab_name = [""] * 38
        self.tab_val = [0] * 38
        self.tab_old = [0] * 38
        self.ctrl_count = 0
        self.sname = [""] * 88
        self.sval = [0] * 88
        self.sold = [0] * 88
        self.sens_count = 0
        self.post_controls_pending = self.post_sensors_pending = self.new_revision = 0
        self.refresh_all_controls = self.refresh_all_sensors = 0
        self.prio2_countdown = 0
        self.revision_hold = 0
        self.pend_ctrl = []
        self.pend_sens = []

    # ------------------------------------------------------------------ helpers
    def violation(self, text):
        self.violations.append(text)
        print("!!! VIOLATION:", text)

    def dbg(self, text):
        if self.verbose:
            print("    [stove]", text)

    def send(self, text):
        self.outbox.append(text)

    def fill_value(self, p):
        c, f = CONV[p], self.field.get(p, 0)
        if c == "u8":
            return f & 0xff
        if c == "s8":
            return signed8(f)
        if c == "d10":
            return (f & 0xff) * 10
        if c == "s10":
            return signed8(f) * 10
        if c == "c180":
            return 180
        if c == "c0":
            return 0
        return f

    def apply_value(self, p, v):
        c = CONV[p]
        name = self.tab_name[p] or f"pos{p}"
        if c in ("c180", "c0"):
            return
        if c == "u8" and not 0 <= v <= 255:
            self.violation(f"apply {name}={v}: does not fit a byte, stove would store {v & 0xff}")
        if c == "s8" and not -128 <= v <= 255:
            self.violation(f"apply {name}={v}: does not fit a byte")
        if c == "d10" and not 0 <= c_div(v, 10) <= 255:
            self.violation(f"apply {name}={v}: /10 does not fit a byte")
        if c == "s10" and not -128 <= c_div(v, 10) <= 127:
            self.violation(f"apply {name}={v}: /10 does not fit a signed byte")
        new = {"u8": v & 0xff, "s8": v & 0xff, "d10": c_div(v, 10) & 0xff,
               "s10": c_div(v, 10) & 0xff, "i32": v}[c]
        if self.field.get(p) != new:
            before = self.fill_value(p)
            self.field[p] = new
            after = self.fill_value(p)
            self.applied.append((p, name, before, after))
            print(f"    APPLY pos {p} ({name}): {before} -> {after}")

    def sensor_state(self, i):
        t = self.tick_no // 20000
        if i == 0:
            return 215 + (t % 3)
        if i == 3:
            return 400 + (t % 5)
        if i == 4:
            return 120 + (t % 2)
        return i * 3

    # ------------------------------------------------------------------ intake
    def feed(self, data):
        for b in data:
            if len(self.ring) >= RING_MAX:
                self.violation("stove RX ring full, bytes dropped (stick sends faster than the stove reads)")
                return
            self.ring.append(b)

    def run_ticks(self, n):
        for _ in range(n):
            self.tick_no += 1
            if self.ring:
                b = self.ring.popleft()
                if len(self.buf) < BUF_MAX:
                    self.buf.append(b)
                else:
                    self.violation("message exceeds the stove's 2048-byte buffer")
                self.idle = TICK_IDLE
            elif self.idle > 0:
                self.idle -= 1
                if self.idle == 0:
                    data = bytes(self.buf)
                    self.buf = bytearray()
                    self.process(data)

    # ------------------------------------------------------------------ handler
    def process(self, data):
        text = data.decode("latin1")
        show("<- stick:", text)
        if len(data) >= BUF_MAX:
            self.violation(f"message of {len(data)} bytes leaves no NUL in the stove buffer")
        for ch in data:
            if not ((ch > 0x1f or ch in (2, 3, 6, 9, 10, 13, 0x15)) and ch < 0x7f):
                self.violation(f"character 0x{ch:02x} the stove rejects")
                break
        hits = sum(len(re.findall(re.escape(k) + r"(?![A-Z_])", text)) for k in KEYWORDS)
        if hits > 1:
            self.violation(f"{hits} commands in one stove buffer (messages ran together): {shorten(text, 90)}")
        cb = CBuf(data)

        p = cb.strstr("GET_CDCDEVICE_VERSION")
        if p is not None:
            self.h_version(cb, p)
        p = cb.strstr("POST_CDCDEVICE_STATUS")
        if p is not None:
            self.h_post_status()
        p = cb.strstr("GET_CDCDEVICE_STATUS")
        if p is not None:
            self.h_cdc_status(cb, p)
        p = cb.strstr("GET_NETWORKS")
        if p is not None:
            self.h_networks(cb, p)
        p = cb.strstr("TRANSFER_COMPLETED")
        if p is not None:
            self.h_transfer()
            return
        p = cb.strstr("GET_REVISION")
        if p is not None:
            self.h_revision(cb, p)
            return
        p = cb.strstr("GET_CONTROLS")
        if p is not None:
            self.h_controls(cb, p)
            return
        p = cb.strstr("GET_SENSORS")
        if p is not None:
            self.h_sensors(cb, p)

    def h_version(self, cb, p):
        toks = []
        t = cb.strtok(p, "=; ")
        while t is not None and len(toks) < 10:
            toks.append(t)
            t = cb.strtok(None, "=; ")
        try:
            bl, app, rev, dev = int(toks[3]), int(toks[5]), int(toks[7]), int(toks[9])
        except (IndexError, ValueError):
            self.violation(f"version message not parseable: {toks}")
            return
        self.cdc_device = dev & 0xff
        self.cdc.update(bl_version=bl, app_version=app, app_revision=rev)
        ok = (dev == 3 and app == 201) or (dev == 1 and app == 112)
        self.version_ok = ok
        print(f"    version: cdc_device={dev} app_version={app} -> {'OK' if ok else 'INVALID'}")
        if not ok:
            self.violation("version check fails (stove would treat the stick as incompatible)")
        self.send("GET_CDCDEVICE_VERSION_FINISHED")

    def h_post_status(self):
        if self.cdc_device == 0:
            self.send("GET_CDCDEVICE_VERSION_UNFINISHED")
            return
        c = self.cdc
        c["monitoring"] = 0
        c["on_off"] = 1
        c["protocol"] = "1"
        ssid = self.wifi.get("ssid", "")
        hexs = ssid.encode("utf-8").hex().upper() if self.cdc_device == 3 else ssid
        key = self.wifi.get("key", "")
        # hex SSID is written unbounded into +0x35, then the key is copied to +0x74 (= index 63)
        ssid_field = hexs[:63] + key if len(hexs) >= 63 else hexs
        ints = [c["monitoring"], c["on_off"], c["scan_command"], c["init_command"],
                c["initialised"], c["symbol"], c["error"], c["bl_version"], c["app_version"],
                c["app_revision"], c["spwf_version"], signed8(c["rssi"])]
        strs = [c["id"], c["token"], c["protocol"], ssid_field, key, c["ip"], c["mac"]]
        body = "POST_CDCDEVICE_STATUS=0;\n" + "".join(f"{v}\n" for v in ints) + "".join(f"{s}\n" for s in strs)
        if self.cdc_device == 3:
            body += f"{c['update_dialogue']}\n"
        if len(body) >= 256:
            self.violation(f"POST_CDCDEVICE_STATUS reply {len(body)} bytes overflows the stove's 256-byte buffer")
        self.send(body)

    def h_cdc_status(self, cb, p):
        if self.cdc_device == 0:
            self.send("GET_CDCDEVICE_VERSION_UNFINISHED")
            return
        rest = cb.cstr_from(p)
        for k in self.cdc:
            self.cdc[k] = "" if CDC_TYPE[k] == 1 else 0

        def tok(delim):
            nonlocal rest
            i = rest.find(delim)
            if i < 0:
                return 1, None
            val = rest[:i]
            rest = rest[i + len(delim):]
            return (2, None) if len(val) >= 0x80 else (0, val)

        for d in ("=;\n", "=;\n", "\n"):
            if tok(d)[0] != 0:
                self.violation(f"CDC status: header delimiter {d!r} missing (fields would shift)")
                return
        idx = 0
        shown = []
        while True:
            r, val = tok("\n")
            if r != 0:
                break
            name, off, typ = CDC_FIELDS[idx]
            if off > 0x127:
                print("    CDC status: too many entries (stove warns and stops)")
                break
            room = CDC_FIELDS[idx + 1][1] - off
            if typ == 1:
                if len(val) + 1 > room:
                    self.violation(f"CDC status field {name}: {len(val)} chars, room {room - 1}")
                self.cdc[name] = val
            else:
                self.cdc[name] = atoi(val) & (0xffff if typ == 2 else 0xff)
            shown.append(f"{name}={'***' if name == 'wpa2' else val}")
            idx += 1
        if self.f95:
            self.cdc["scan_command"] = 1
        if self.cdc_device == 3 and self.cdc["update_dialogue"]:
            self.violation(f"CDC status update_dialogue={self.cdc['update_dialogue']} would open the stove's update dialogue")
        print(f"    CDC status: {idx} fields: " + ", ".join(shown))

    def h_networks(self, cb, p):
        cb.strtok(p, "=")
        cb.strtok(None, "\n")
        line = cb.strtok(None, "\n")
        valid = 0
        while line is not None and valid < 16:
            j = len(line) - 1
            while j > 0:
                if line[j] == "=":
                    if j < 0x3f:
                        name, rssi = line[:j], atoi(line[j + 1:])
                        if not 2 <= len(name) <= 0x3e or not -99 <= rssi <= -1:
                            self.violation(f"network entry rejected by the stove: {line!r}")
                        else:
                            if self.cdc_device == 3 and not re.fullmatch(r"(?:[0-9A-F]{2})+", name):
                                self.violation(f"network SSID not hex-encoded for cdc_device 3: {name!r}")
                            valid += 1
                        break
                    self.dbg("SSID TOO LONG")
                j -= 1
            line = cb.strtok(None, "\n")
        print(f"    networks: {valid} valid entries")
        self.f95 = 0
        self.send("GET_NETWORKS_FINISHED")

    def parse_table(self, cb, p, limit, names, vals, kind):
        cb.strtok(p, "=; ")
        flag = atoi(cb.strtok(None, "=; ")) or 0
        count = 0
        t = cb.strtok(None, "=; ")
        while t is not None:
            if count > limit - 1:
                print(f"    {kind}: WARNING TOO MUCH ENTRIES")
                break
            if len(t) + 1 > NAME_SLOT:
                self.violation(f"{kind} name {t!r} longer than {NAME_SLOT - 1} chars")
            names[count] = t
            t = cb.strtok(None, "=; ")
            if t is None:
                self.violation(f"{kind}: name {names[count]!r} without value (atoi(NULL) on the stove)")
                vals[count] = 0
            else:
                vals[count] = atoi(t)
            t = cb.strtok(None, "=; ")
            count += 1
        return flag, count

    def h_controls(self, cb, p):
        self.ctrl_count = 0
        flag, cnt = self.parse_table(cb, p, 38, self.tab_name, self.tab_val, "controls")
        self.ctrl_count = cnt
        print(f"    GET_CONTROLS flag={flag} entries={cnt}")
        if flag == 0:
            self.refresh_all_controls = 1
            return
        if self.post_controls_pending or self.post_sensors_pending:
            print("    NOT GETTING ANYTHING (transfer pending) -> not applied")
            return
        if cnt < 38:
            self.violation(f"apply with only {cnt} entries: the stove reads all positions up to 37")
        for pos in range(1, 38):
            self.apply_value(pos, self.tab_val[pos])
        for i in range(cnt):
            self.tab_old[i] = self.tab_val[i]
        print("    GET_CONTROLS_FINISHED")

    def h_sensors(self, cb, p):
        self.sens_count = 0
        flag, cnt = self.parse_table(cb, p, 88, self.sname, self.sval, "sensors")
        self.sens_count = cnt
        print(f"    GET_SENSORS flag={flag} entries={cnt}")
        if flag == 0:
            self.refresh_all_sensors = 1
            self.prio2_countdown = 0

    def h_revision(self, cb, p):
        toks = []
        t = cb.strtok(p, "=; ")
        while t is not None and len(toks) < 6:
            toks.append(t)
            t = cb.strtok(None, "=; ")
        if len(toks) < 6:
            self.violation(f"GET_REVISION not parseable: {toks}")
            return
        self.cdc["rssi"] = atoi(toks[1]) & 0xff
        rev = atoi(toks[3])
        if self.tab_val[0] < rev:
            self.dbg(f"new revision detected {self.tab_val[0]} -> {rev}")
            self.tab_val[0] = rev
            if self.revision_hold == 1:
                self.revision_hold = 0
            else:
                self.new_revision = 1
        if self.prio2_countdown > 0:
            self.prio2_countdown -= 1
        for pos in range(1, 38):
            self.tab_val[pos] = self.fill_value(pos)
        if not self.post_controls_pending:
            self.refresh_controls()
        if self.prio2_countdown == 0:
            self.prio2_countdown = 30
            self.refresh_all_controls = 1
            self.refresh_all_sensors = 1
            for i in range(88):
                self.sval[i] = self.sensor_state(i)
        else:
            for i in PRIO1_SENSORS:
                self.sval[i] = self.sensor_state(i)
        if not self.post_sensors_pending:
            self.refresh_sensors()

    def refresh_controls(self):
        n = self.ctrl_count
        self.pend_ctrl = []
        if self.new_revision:
            if self.prio2_countdown == 0:
                self.dbg("REFRESH_CONTROLS_DELAYED_CAUSE_OF_PRIO2")
                return
            self.new_revision = 0
            for i in range(1, n):
                if self.tab_old[i] != self.tab_val[i]:
                    self.post_controls_pending = 1
            if not self.post_controls_pending:
                self.dbg("REFRESH_CONTROLS_DELAYED")
                return
            self.post_controls_pending = 0
            self.dbg("SOMETHING_CHANGED")
        if self.refresh_all_controls == 1:
            self.refresh_all_controls = 0
            self.pend_ctrl = list(range(n))
            self.dbg("REFRESH_ALL_CONTROLS")
        else:
            if any(self.tab_old[i] != self.tab_val[i] for i in range(n)):
                self.tab_old[0] = 0xff
                self.dbg("REVISION_DELETED")
            self.pend_ctrl = [i for i in range(n) if self.tab_old[i] != self.tab_val[i]]
        if self.pend_ctrl:
            self.post_controls_pending = 1

    def refresh_sensors(self):
        n = self.sens_count
        if self.refresh_all_sensors == 1:
            self.refresh_all_sensors = 0
            self.pend_sens = list(range(n))
        else:
            self.pend_sens = [i for i in range(n) if self.sold[i] != self.sval[i]]
        if self.pend_sens:
            self.post_sensors_pending = 1

    def h_transfer(self):
        if self.post_controls_pending == 1:
            self.post_controls_pending = 0
            self.send(self.post("POST_CONTROLS=0; ", self.pend_ctrl, self.tab_name, self.tab_val, self.tab_old))
            self.posts["controls"] += 1
        elif self.post_sensors_pending == 1:
            self.post_sensors_pending = 0
            self.send(self.post("POST_SENSORS=0; ", self.pend_sens, self.sname, self.sval, self.sold))
            self.posts["sensors"] += 1

    def post(self, head, pend, names, vals, olds):
        body = head
        for i in pend:
            entry = f"{names[i]}={vals[i]}; "
            if len(entry) >= 64:
                self.violation(f"post entry {entry!r} overflows the stove's 64-byte buffer")
            body += entry
            olds[i] = vals[i]
        if len(body) >= 2048:
            self.violation(f"{head.split('=')[0]} body {len(body)} bytes overflows the stove's 2048-byte buffer")
        return body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("--wifi", default=None)
    ap.add_argument("--seconds", type=float, default=180)
    ap.add_argument("--tick-ms", type=float, default=1.0, help="stove handler call period")
    ap.add_argument("--set-onoff-at", type=float, default=None, help="switch the stove on at the display after N s")
    ap.add_argument("--restart-at", type=float, default=None, help="simulate a stove reboot after N s")
    ap.add_argument("--request-scan-at", type=float, default=None, help="start a WLAN scan on the display after N s")
    ap.add_argument("--no-reset", action="store_true", help="do not reset the ESP32 at start")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()
    wifi = {}
    if args.wifi:
        with open(args.wifi, encoding="utf-8") as f:
            wifi = json.load(f)
    stove = Stove(wifi, args.verbose)

    ser = serial.Serial()
    ser.port = args.port
    ser.baudrate = 115200
    ser.timeout = 0
    ser.dtr = False
    ser.rts = False
    ser.open()
    if not args.no_reset:  # RTS -> EN: reset pulse, IO0 stays high (normal boot)
        ser.rts = True
        time.sleep(0.15)
        ser.rts = False
    t0 = time.perf_counter()
    boot_until = t0 + 1.5  # discard the ESP32 boot log
    last = t0
    acc = 0.0
    events = {"onoff": args.set_onoff_at, "restart": args.restart_at, "scan": args.request_scan_at}
    print(f"simulator on {args.port}, tick {args.tick_ms} ms, {args.seconds:.0f} s", flush=True)
    while True:
        now = time.perf_counter()
        el = now - t0
        if el > args.seconds:
            break
        data = ser.read(4096)
        if data and now >= boot_until:
            stove.feed(data)
        acc += (now - last) * 1000.0 / args.tick_ms
        last = now
        n = int(acc)
        if n:
            acc -= n
            stove.run_ticks(min(n, 200000))
        for reply in stove.outbox:
            ser.write(reply.encode("latin1"))
            show("-> stove:", reply)
        stove.outbox.clear()
        if events["onoff"] is not None and el > events["onoff"]:
            events["onoff"] = None
            stove.field[1] = 1
            print(f"    [{el:.0f}s display] stove switched on at the panel")
        if events["restart"] is not None and el > events["restart"]:
            events["restart"] = None
            stove.reboot()
            print(f"    [{el:.0f}s stove] REBOOT")
        if events["scan"] is not None and el > events["scan"]:
            events["scan"] = None
            stove.f95 = 1
            print(f"    [{el:.0f}s display] WLAN scan requested")
        time.sleep(0.001)
    ser.close()
    print()
    print("==== summary ====")
    print("version ok:", stove.version_ok)
    print("controls registered:", stove.ctrl_count, " sensors registered:", stove.sens_count)
    print("posts:", dict(stove.posts))
    print("applied changes:", [(n, a, b) for _, n, a, b in stove.applied] or "none")
    print("violations:", len(stove.violations))
    for v, cnt in collections.Counter(stove.violations).most_common():
        print("  ", cnt, "x", v)
    return 1 if stove.violations else 0


if __name__ == "__main__":
    sys.exit(main())
