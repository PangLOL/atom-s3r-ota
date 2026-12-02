"""Rasterize the sniffer gauge face and check the GL packet still matches.

Run from anywhere:
    python3 preview/render_gauge_preview.py

Writes preview/gauge_band_128.png. The pixels are the panel: black,
the four labels, the four numbers, and the bars. No playfield.
"""

import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

import gauge_now
import main as sniffer


class Surface(object):
    def __init__(self):
        self.px = [0] * (sniffer.W * sniffer.H)
        self.screens = 0
        self.rects = 0
        self.full = 0

    def fillScreen(self, color):
        self.screens += 1
        if color == sniffer.COL_BG and sniffer.W == 128 and sniffer.H == 128:
            self.full += 1
        for i in range(len(self.px)):
            self.px[i] = color

    def fillRect(self, x, y, w, h, color):
        self.rects += 1
        if w >= sniffer.W and h >= sniffer.H:
            self.full += 1
        x = int(x)
        y = int(y)
        w = int(w)
        h = int(h)
        for yy in range(y, y + h):
            if yy < 0 or yy >= sniffer.H:
                continue
            row = yy * sniffer.W
            for xx in range(x, x + w):
                if 0 <= xx < sniffer.W:
                    self.px[row + xx] = color


def _rgb(color):
    return bytes(((color >> 16) & 255, (color >> 8) & 255, color & 255))


def write_png(path, px, scale=1):
    w = sniffer.W * scale
    h = sniffer.H * scale
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        sy = y // scale
        row = sy * sniffer.W
        for x in range(w):
            raw.extend(_rgb(px[row + (x // scale)]))
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    png += chunk(b"IEND", b"")
    path.write_bytes(png)


def _hold_values():
    sweep = sniffer.Sweep()
    sweep.start(0)
    # 4000 accel + 800 boost hold + 1200 settle. t=6000 is the 80 km/h hold.
    values = {}
    if not sweep.step(6000, values):
        raise SystemExit("sweep hold returned nothing")
    return values


def _check_layout():
    if sniffer.CELL_W <= 0 or sniffer.CELL_H <= 0:
        raise SystemExit("gauge cell collapsed")
    for key, label, lo, hi, col, row, mode in sniffer.GAUGES:
        if sniffer.text_width(label, sniffer.LABEL_SCALE) > sniffer.CELL_W:
            raise SystemExit("label %s does not fit" % label)
        x, y = sniffer.cell_origin(col, row)
        if x < 0 or y < 0 or x + sniffer.CELL_W > sniffer.W or y + sniffer.BAR_DY + sniffer.BAR_H > sniffer.H:
            raise SystemExit("cell %s leaves the panel" % key)
    if sniffer.text_width("8000", sniffer.NUM_SCALE) > sniffer.CELL_W:
        raise SystemExit("rpm digits do not fit")
    if sniffer.text_width("-40", sniffer.NUM_SCALE) > sniffer.CELL_W:
        raise SystemExit("coolant digits do not fit")


def _check_packet(values):
    if not gauge_now.self_test():
        raise SystemExit("gauge_now self_test failed")
    link = gauge_now.GaugeLink(period_ms=1)
    if link.period_ms != 20:
        raise SystemExit("period floor moved off 20 ms")
    if gauge_now.GL_PACKET_SIZE != 16 or gauge_now.GL_CHANNEL_DEFAULT != 1:
        raise SystemExit("GL header constants changed")
    spd, rpm, tps, clt, brake, live = sniffer.link_fields(values, True, True)
    packet = gauge_now.encode(7, spd, rpm, tps, clt, brake, live)
    if len(packet) != 16:
        raise SystemExit("packet is not 16 bytes")
    # P4 radio.c reads these offsets. Do not renumber them.
    if packet[0] != 0x47 or packet[1] != 0x4C or packet[2] != 1:
        raise SystemExit("magic or version moved")
    seq = packet[4] | (packet[5] << 8)
    speed = packet[6] | (packet[7] << 8)
    got_rpm = packet[8] | (packet[9] << 8)
    if seq != 7 or speed != 80 or got_rpm != 3040 or packet[10] != 14 or packet[11] != 96:
        raise SystemExit("packet fields do not match the P4 layout: %s" % packet.hex())
    if packet[3] & 0x01:
        raise SystemExit("bench sweep must not set the live-CAN flag")
    if packet[12] != 0:
        raise SystemExit("brake byte moved")
    decoded = gauge_now.decode(packet)
    if decoded["live_can"] or decoded["brake"] or decoded["tps_pct"] != 14:
        raise SystemExit("decode mismatch %s" % decoded)
    road = sniffer.link_fields(
        {"spd": 88.0, "rpm": 3200.0, "tps": 255.0, "clt": 90.0, "brk": 1.0},
        False,
        True,
    )
    if road != (88.0, 3200.0, 100, 90.0, True, True):
        raise SystemExit("road sample changed: %s" % (road,))

    class Link(object):
        def __init__(self):
            self.n = 0
        def tick(self, **_kw):
            self.n += 1
            return False

    link = Link()
    last = [None, None, None, None, None, None]
    parked = {"spd": 0.0, "rpm": 800.0, "tps": 0.0, "clt": 70.0, "brk": 0.0}
    sniffer.publish_changed(link, parked, False, False, last)
    sniffer.publish_changed(link, dict(parked), False, False, last)
    if link.n != 1:
        raise SystemExit("unchanged sample was stored again")
    parked["spd"] = 11.2
    sniffer.publish_changed(link, parked, False, False, last)
    if link.n != 2:
        raise SystemExit("a new speed was not stored")
    parked["spd"] = 11.4
    sniffer.publish_changed(link, parked, False, False, last)
    if link.n != 2:
        raise SystemExit("sub-kph noise was stored")


def _check_paint(values):
    lcd = Surface()
    face = sniffer.GaugeFace(lcd)
    face.paint(values, False)
    if face.clears != 1 or lcd.screens != 1:
        raise SystemExit("first paint did not clear once")
    rects = lcd.rects
    screens = lcd.screens
    full = lcd.full
    face.paint(values, False)
    if lcd.screens != screens or lcd.full != full or lcd.rects != rects or face.clears != 1:
        raise SystemExit("repaint of the same sample touched the panel")
    moved = dict(values)
    moved["spd"] = 10.0
    moved["rpm"] = 1200.0
    face.paint(moved, False)
    if lcd.screens != 1 or lcd.full != 1 or face.clears != 1:
        raise SystemExit("a value change cleared the panel")
    if lcd.rects <= rects:
        raise SystemExit("a value change did not repaint a bar")
    # Corner opposite the fault dot stays black. The old playfield sky was 0x3AA4F0.
    if lcd.px[0] != sniffer.COL_BG:
        raise SystemExit("origin is not black")
    if 0x3AA4F0 in lcd.px:
        raise SystemExit("playfield sky is still on the panel")


def _check_can():
    # 0x158 speed 88.00 km/h, 0x17C rpm 3200 and brake, 0x13A tps 15, 0x324 clt 90.
    spd = sniffer.decode_frame(0x158, bytes((0x22, 0x60)))
    rpm = sniffer.decode_frame(0x17C, bytes((0, 0, 0x0C, 0x80, 0x01)))
    tps = sniffer.decode_frame(0x13A, bytes((0, 15)))
    clt = sniffer.decode_frame(0x324, bytes((130,)))
    if spd != ("spd", 88.0) or rpm != ("rpm", 3200.0):
        raise SystemExit("speed/rpm decode changed")
    if tps != ("tps", 15.0) or clt != ("clt", 90.0):
        raise SystemExit("throttle/coolant decode changed")
    if sniffer.tps_percent(15) != 6:
        raise SystemExit("throttle percent changed")


class _OneFrame(object):
    """One speed frame, then empty. any()/recv() match the sniffer's calls."""

    def __init__(self):
        self.left = 1

    def any(self, *_args):
        return self.left > 0

    def recv(self, *_args, **_kwargs):
        if self.left <= 0:
            return None
        self.left -= 1
        return (0x158, False, False, 2, bytes((0x03, 0xE8)))


class _QuietBus(object):
    def any(self, *_args):
        return False

    def recv(self, *_args, **_kwargs):
        return None


class _UnknownFrame(object):
    """A frame that is not a gauge ID. It is still CAN input."""

    def __init__(self):
        self.left = 1

    def any(self, *_args):
        return self.left > 0

    def recv(self, *_args, **_kwargs):
        if self.left <= 0:
            return None
        self.left -= 1
        return (0x001, False, False, 1, bytes((0x00,)))


def _check_sweep_loop():
    """Auto-sweep ends on a frame and stays off. A press still runs.

    main() must keep _auto_sweep_run global. The assignment that clears
    it when a sweep ends is what made the desk loop raise UnboundLocalError.
    """
    code = sniffer.main.__code__
    if "_auto_sweep_run" in code.co_varnames:
        raise SystemExit("main() treats _auto_sweep_run as a local")
    if "_auto_sweep_enabled" in code.co_varnames:
        raise SystemExit("main() treats _auto_sweep_enabled as a local")

    saved_run = sniffer._auto_sweep_run
    saved_enabled = sniffer._auto_sweep_enabled
    try:
        sniffer._auto_sweep_run = False
        sniffer._auto_sweep_enabled = True
        values = {"spd": 0.0, "rpm": 800.0, "tps": 0.0, "clt": 70.0, "brk": 0.0}
        if sniffer.pull_frames(_QuietBus(), values) != 0 or not sniffer._auto_sweep_enabled:
            raise SystemExit("a quiet bus turned auto-sweep off")

        auto = sniffer.Sweep()
        sniffer._begin_auto_sweep(auto, 1000)
        if not auto.active or not sniffer._auto_sweep_run:
            raise SystemExit("auto-sweep did not arm")
        # This is the read that raised once the sweep was active.
        if auto.active and sniffer._auto_sweep_run:
            sniffer._cut_auto_sweep(auto, _OneFrame(), values, 1000, 0)
        if auto.active or sniffer._auto_sweep_run:
            raise SystemExit("live CAN left the auto-sweep running")
        if sniffer._auto_sweep_enabled:
            raise SystemExit("a CAN frame left auto-sweep enabled")
        if abs(values.get("spd", 0) - 10.0) > 0.01:
            raise SystemExit("auto-sweep cut did not take the CAN frame")
        due, _armed, _idle = sniffer.auto_sweep_due(
            100000, 0, False, False, True, None, sniffer._auto_sweep_enabled
        )
        if due:
            raise SystemExit("auto-sweep started again after CAN went quiet")

        button = sniffer.Sweep()
        sniffer._begin_button_sweep(button, 2000)
        if not button.active or sniffer._auto_sweep_run:
            raise SystemExit("single press did not start an uncut sweep")
        before = dict(values)
        held = sniffer._cut_auto_sweep(button, _OneFrame(), values, 2000, 2000)
        if not button.active or values != before or held != 2000:
            raise SystemExit("CAN cut a single-press sweep")
        if not button.step(2000, values):
            raise SystemExit("single-press sweep did not step")
        if not button.active:
            raise SystemExit("single-press sweep ended on its first step")

        started = button._t0
        sniffer.toggle_auto_sweep(0)
        if not sniffer._auto_sweep_enabled:
            raise SystemExit("double press did not turn auto-sweep back on")
        if not button.active or button._t0 != started:
            raise SystemExit("double press started or stopped a sweep")
        due, armed, idle = sniffer.auto_sweep_due(0, 0, False, False, False, None, True)
        if due:
            raise SystemExit("turning auto-sweep on started a sweep immediately")
        due, _armed, _idle = sniffer.auto_sweep_due(20000, 0, False, False, armed, idle, True)
        if not due:
            raise SystemExit("auto-sweep did not arm 20 s after it was turned back on")
        sniffer.pull_frames(_UnknownFrame(), {})
        if sniffer._auto_sweep_enabled:
            raise SystemExit("a later CAN frame left auto-sweep on")
        sniffer.toggle_auto_sweep(0)
        if not sniffer._auto_sweep_enabled:
            raise SystemExit("double press did not turn auto-sweep on after the later frame")
        sniffer.toggle_auto_sweep(0)
        if sniffer._auto_sweep_enabled:
            raise SystemExit("double press did not turn auto-sweep off")
    finally:
        sniffer._auto_sweep_run = saved_run
        sniffer._auto_sweep_enabled = saved_enabled


def _check_flags():
    if sniffer.OTA_ENABLED or sniffer.BOOST_VFX:
        raise SystemExit("OTA or boost VFX is on")
    due, armed, idle = sniffer.auto_sweep_due(10000, 0, False, False, True, None, True)
    if not due or armed:
        raise SystemExit("auto-sweep did not arm at 10 s")
    blocked, armed, idle = sniffer.auto_sweep_due(10000, 0, False, True, True, None, True)
    if blocked:
        raise SystemExit("live CAN did not block auto-sweep")


def main():
    _check_layout()
    _check_flags()
    _check_sweep_loop()
    _check_can()
    values = _hold_values()
    for key in ("spd", "rpm", "tps", "clt"):
        if abs(values[key] - sniffer.PREVIEW_VALUES[key]) > 0.01:
            raise SystemExit("preview drifted from the 80 km/h hold: %s" % values)
    _check_packet(values)
    _check_paint(values)
    lcd = Surface()
    face = sniffer.GaugeFace(lcd)
    face.paint(sniffer.PREVIEW_VALUES, False)
    out = Path(__file__).resolve().parent / "gauge_band_128.png"
    write_png(out, lcd.px, 1)
    zoom = Path("/tmp/gauge_band_512.png")
    write_png(zoom, lcd.px, 4)
    print("wrote", out, out.stat().st_size)
    print("wrote", zoom, zoom.stat().st_size)


if __name__ == "__main__":
    main()
