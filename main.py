"""CAN sniffer for the M5Stack Atom S3R.

The panel shows the same 2x2 gauges as the old bottom band: RPM, speed,
throttle, coolant. The playfield is gone, so those four cells sit on
black and each one has a label. No Sonic, no scenery, no ring HUD, no
boost drawing, and no pixidx.bin.

OTA_ENABLED and BOOST_VFX stay false. This file is not an OTA publish.
version.json is unchanged.

ESP-NOW is gauge_now.py. start() brings up STA and ESP-NOW on this
thread, then a worker sends the 16-byte GL packet about every 20 ms.
tick() only stores the latest sample. The panel paint never calls
espnow.send and never gates a send. A new CAN frame or auto-sweep step
is stored before the bars are touched.

A later USB flash writes two files and nothing else from this tree:
    main.py
    gauge_now.py
It does not write pixidx.bin, secrets.py, boot.py, or ota_client.py.
"""

import time

try:
    import gauge_now
except ImportError:
    gauge_now = None


OTA_ENABLED = False
BOOST_VFX = False

CAN_TX_PIN = 5
CAN_RX_PIN = 6
CAN_BITRATE = 500000

ID_SPEED = 0x158
ID_RPM = 0x17C
ID_THROTTLE = 0x13A
ID_COOLANT = 0x324

SPEED_MIN, SPEED_MAX = 0.0, 180.0
RPM_MIN, RPM_MAX = 0, 8000
TPS_MIN, TPS_MAX = 0, 255
CLT_MIN, CLT_MAX = -40, 125

WATCHDOG_MS = 2000
CAN_INIT_MS = 2000
LOOP_MS = 5
FRAME_MIN_MS = 16

# With no CAN, the first auto-sweep starts 10 s after the gauges are up,
# then 20 s after each run returns to rest. Any received CAN frame turns
# auto-sweep off, and it does not start again on its own. A frame also
# ends an auto-sweep that is already running. A single press still runs
# a bench sweep to the end and does not read the bus. A double press
# inside 320 ms toggles auto-sweep and does not start a sweep.
AUTO_SWEEP_BOOT_MS = 10000
AUTO_SWEEP_IDLE_MS = 20000
AUTO_SWEEP_DOUBLE_MS = 320
_auto_sweep_enabled = True
_auto_sweep_run = False

W, H = 128, 128
MARGIN_X = 8
MARGIN_Y = 9
GUTTER_X = 8
GUTTER_Y = 10
CELL_W = (W - MARGIN_X * 2 - GUTTER_X) // 2
CELL_H = (H - MARGIN_Y * 2 - GUTTER_Y) // 2
LABEL_SCALE = 1
NUM_SCALE = 2
LABEL_DY = 0
NUM_DY = 12
NUM_H = 7 * NUM_SCALE
BAR_DY = 32
BAR_H = 14

COL_BG = 0x000000
COL_TRACK = 0x2A2A2A
COL_ORANGE = 0xFF8C00
COL_LABEL = 0xF2F2F2
COL_NUM = 0xFFFFFF
COL_ERR = 0xFF1744

# Same corners as the playfield band: RPM | speed / throttle | coolant.
# mode "orange" is speed. The other three use the green-to-red ramp.
GAUGES = (
    ("rpm", "RPM", RPM_MIN, RPM_MAX, 0, 0, "value"),
    ("spd", "SPEED", SPEED_MIN, SPEED_MAX, 1, 0, "orange"),
    ("tps", "THROTTLE", TPS_MIN, TPS_MAX, 0, 1, "value"),
    ("clt", "COOLANT", CLT_MIN, CLT_MAX, 1, 1, "value"),
)

# 5x7, same weight as the old HUD digits. Original shapes, not a ripped set.
GLYPH = {
    "0": (0b01110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110),
    "1": (0b00100, 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110),
    "2": (0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111),
    "3": (0b01110, 0b10001, 0b00001, 0b00110, 0b00001, 0b10001, 0b01110),
    "4": (0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010),
    "5": (0b11111, 0b10000, 0b11110, 0b00001, 0b00001, 0b10001, 0b01110),
    "6": (0b01110, 0b10000, 0b11110, 0b10001, 0b10001, 0b10001, 0b01110),
    "7": (0b11111, 0b00001, 0b00010, 0b00100, 0b00100, 0b00100, 0b00100),
    "8": (0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110),
    "9": (0b01110, 0b10001, 0b10001, 0b10001, 0b01111, 0b00001, 0b01110),
    "-": (0b00000, 0b00000, 0b00000, 0b11111, 0b00000, 0b00000, 0b00000),
    "A": (0b01110, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001),
    "C": (0b01110, 0b10001, 0b10000, 0b10000, 0b10000, 0b10001, 0b01110),
    "D": (0b11110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b11110),
    "E": (0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b11111),
    "H": (0b10001, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001),
    "L": (0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b11111),
    "M": (0b10001, 0b11011, 0b10101, 0b10101, 0b10001, 0b10001, 0b10001),
    "N": (0b10001, 0b11001, 0b10101, 0b10011, 0b10001, 0b10001, 0b10001),
    "O": (0b01110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110),
    "P": (0b11110, 0b10001, 0b10001, 0b11110, 0b10000, 0b10000, 0b10000),
    "R": (0b11110, 0b10001, 0b10001, 0b11110, 0b10100, 0b10010, 0b10001),
    "S": (0b11111, 0b10000, 0b11110, 0b00001, 0b00001, 0b10001, 0b01110),
    "T": (0b11111, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100),
    "U": (0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110),
}

# Bench hold the preview paints: 80 km/h, matching RPM / throttle / coolant.
PREVIEW_VALUES = {"spd": 80.0, "rpm": 3040.0, "tps": 36.0, "clt": 96.0, "brk": 0.0}


def _ticks():
    fn = getattr(time, "ticks_ms", None)
    if fn is None:
        return int(time.time() * 1000)
    return fn()


def _tdiff(later, earlier):
    fn = getattr(time, "ticks_diff", None)
    if fn is None:
        return later - earlier
    return fn(later, earlier)


def _sleep_ms(ms):
    if ms <= 0:
        return
    try:
        time.sleep_ms(ms)
    except AttributeError:
        time.sleep(ms / 1000.0)


def clamp(value, lo, hi):
    if value < lo:
        return lo
    if value > hi:
        return hi
    return value


def _iround(value):
    if value >= 0:
        return int(value + 0.5)
    return int(value - 0.5)


def be16(data, offset):
    return (data[offset] << 8) | data[offset + 1]


def decode_frame(can_id, data):
    n = len(data)
    if can_id == ID_SPEED and n >= 2:
        return "spd", be16(data, 0) * 0.01
    if can_id == ID_RPM and n >= 4:
        return "rpm", float(be16(data, 2))
    if can_id == ID_THROTTLE and n >= 2:
        return "tps", float(data[1])
    if can_id == ID_COOLANT and n >= 1:
        return "clt", float(data[0] - 40)
    return None


def tps_percent(raw):
    """0-255 throttle counts to the 0-100 byte the GL packet carries."""
    if raw is None:
        return 0
    pct = int(float(raw) * 100.0 / 255.0 + 0.5)
    if pct < 0:
        return 0
    if pct > 100:
        return 100
    return pct


def _lerp(a, b, t):
    return int(a + (b - a) * t)


def value_rgb(t):
    """Green at rest, yellow in the middle, red at the top. Speed stays orange."""
    if t <= 0:
        return 0x00C853
    if t >= 1:
        return 0xFF1744
    if t < 0.5:
        u = t * 2.0
        r, g, b = _lerp(0x00, 0xFF, u), _lerp(0xC8, 0xD6, u), _lerp(0x53, 0x00, u)
    else:
        u = (t - 0.5) * 2.0
        r, g, b = 0xFF, _lerp(0xD6, 0x17, u), _lerp(0x00, 0x44, u)
    return (r << 16) | (g << 8) | b


def cell_origin(col, row):
    return MARGIN_X + col * (CELL_W + GUTTER_X), MARGIN_Y + row * (CELL_H + GUTTER_Y)


def text_width(text, scale):
    n = len(text)
    if n <= 0:
        return 0
    return n * 5 * scale + (n - 1) * scale


def fill_rect(lcd, x, y, w, h, color):
    if w <= 0 or h <= 0:
        return
    x = int(x)
    y = int(y)
    w = int(w)
    h = int(h)
    if x < 0:
        w += x
        x = 0
    if y < 0:
        h += y
        y = 0
    if x >= W or y >= H:
        return
    if x + w > W:
        w = W - x
    if y + h > H:
        h = H - y
    if w <= 0 or h <= 0:
        return
    lcd.fillRect(x, y, w, h, color)


def draw_text(lcd, x, y, text, color, scale):
    advance = 5 * scale + scale
    for ch in text:
        rows = GLYPH.get(ch)
        if rows is None:
            x += advance
            continue
        for row in range(7):
            bits = rows[row]
            py = y + row * scale
            mask = 0b10000
            col = 0
            while col < 5:
                if bits & mask:
                    fill_rect(lcd, x + col * scale, py, scale, scale, color)
                mask >>= 1
                col += 1
        x += advance


def fill_dot(lcd, x, y, r, color):
    fn = getattr(lcd, "fillCircle", None)
    if fn is not None:
        fn(int(x), int(y), int(r), color)
        return
    fill_rect(lcd, x - r, y - r, r * 2 + 1, r * 2 + 1, color)


def gauge_read(key, raw, lo, hi):
    """Return frac, fill width, clamped value. Missing samples sit at empty."""
    if raw is None:
        return 0.0, 0, lo
    value = clamp(raw, lo, hi)
    span = hi - lo
    frac = ((value - lo) / span) if span else 0.0
    if frac < 0.0:
        frac = 0.0
    if frac > 1.0:
        frac = 1.0
    return frac, int(frac * CELL_W), value


def shown_int(key, value):
    """Digit shown on the panel. Throttle is the 0-100 packet percent."""
    if key == "tps":
        return tps_percent(value)
    return _iround(value)


def link_fields(values, sweep_on, can_live):
    """Numbers for gauge_now.tick. The live flag is real CAN, not the bench sweep."""
    spd = values.get("spd")
    if spd is None:
        spd = 0.0
    rpm = values.get("rpm")
    if rpm is None:
        rpm = 0.0
    tps = values.get("tps")
    if tps is None:
        tps = 0.0
    clt = values.get("clt")
    if clt is None:
        clt = 0.0
    brake = (values.get("brk") or 0) >= 0.5
    return (spd, rpm, tps_percent(tps), clt, brake, (not sweep_on) and bool(can_live))


def publish_sample(link, values, sweep_on, can_live):
    """Store one sample. Does not draw. Returns False when the worker owns send."""
    if link is None:
        return False
    spd, rpm, tps, clt, brake, live = link_fields(values, sweep_on, can_live)
    return link.tick(
        speed_kph=spd,
        rpm=rpm,
        tps_pct=tps,
        coolant_c=clt,
        brake=brake,
        live_can=live,
    )


def publish_changed(link, values, sweep_on, can_live, last):
    """tick() only when the on-wire sample changed.

    The worker keeps sending the stored snapshot every period, so a parked
    bus does not need a new store. last is a 6-list: speed, rpm, throttle
    percent, coolant, brake, live flag. Rounded the same way encode() is.
    """
    spd = values.get("spd")
    if spd is None:
        spd = 0.0
    rpm = values.get("rpm")
    if rpm is None:
        rpm = 0.0
    tps_raw = values.get("tps")
    if tps_raw is None:
        tps_raw = 0.0
    clt = values.get("clt")
    if clt is None:
        clt = 0.0
    brake = (values.get("brk") or 0) >= 0.5
    live = (not sweep_on) and bool(can_live)
    spd_i = _iround(clamp(spd, 0.0, 400.0))
    rpm_i = _iround(clamp(rpm, 0.0, 20000.0))
    tps_i = tps_percent(tps_raw)
    clt_i = _iround(clamp(clt, -40.0, 125.0))
    if (
        last[0] == spd_i
        and last[1] == rpm_i
        and last[2] == tps_i
        and last[3] == clt_i
        and last[4] == brake
        and last[5] == live
    ):
        return False
    last[0] = spd_i
    last[1] = rpm_i
    last[2] = tps_i
    last[3] = clt_i
    last[4] = brake
    last[5] = live
    return publish_sample(link, values, sweep_on, can_live)


class GaugeFace(object):
    """Four labeled bars on black.

    The panel is cleared once. Later paints only touch a bar whose width
    or color changed, a number whose digits changed, or the fault dot.
    A shrinking bar is the track color on the uncovered span. There is
    no full-screen clear between paints.
    """

    def __init__(self, lcd):
        self.lcd = lcd
        self._ready = False
        self._fill = {}
        self._text = {}
        self._num = {}
        for spec in GAUGES:
            self._fill[spec[0]] = [-1, 0]
            self._text[spec[0]] = None
            self._num[spec[0]] = None
        self._fault = None
        self.clears = 0

    def paint(self, values, fault):
        if not self._ready:
            self._clear_once()
            self._draw_labels()
            self._ready = True
        self._draw_bars(values)
        self._draw_numbers(values)
        self._draw_fault(fault)

    def _clear_once(self):
        self.clears += 1
        fn = getattr(self.lcd, "fillScreen", None)
        if fn is not None:
            fn(COL_BG)
            return
        fill_rect(self.lcd, 0, 0, W, H, COL_BG)

    def _draw_labels(self):
        lcd = self.lcd
        for key, label, lo, hi, col, row, mode in GAUGES:
            x, y = cell_origin(col, row)
            color = COL_ORANGE if mode == "orange" else COL_LABEL
            draw_text(lcd, x, y + LABEL_DY, label, color, LABEL_SCALE)

    def _draw_bars(self, values):
        lcd = self.lcd
        for key, label, lo, hi, col, row, mode in GAUGES:
            frac, fill_w, _value = gauge_read(key, values.get(key), lo, hi)
            color = COL_ORANGE if mode == "orange" else value_rgb(frac)
            x, y0 = cell_origin(col, row)
            y = y0 + BAR_DY
            prev = self._fill[key]
            old_w = prev[0]
            if old_w < 0:
                fill_rect(lcd, x, y, CELL_W, BAR_H, COL_TRACK)
                if fill_w > 0:
                    fill_rect(lcd, x, y, fill_w, BAR_H, color)
            else:
                old_color = prev[1]
                if old_w == fill_w and old_color == color:
                    continue
                if color != old_color and fill_w > 0:
                    fill_rect(lcd, x, y, fill_w, BAR_H, color)
                if fill_w < old_w:
                    fill_rect(lcd, x + fill_w, y, old_w - fill_w, BAR_H, COL_TRACK)
                elif fill_w > old_w:
                    fill_rect(lcd, x + old_w, y, fill_w - old_w, BAR_H, color)
            prev[0] = fill_w
            prev[1] = color

    def _draw_numbers(self, values):
        """Redraw a digit cell that changed. The slot is not wiped as a band.

        A full-width black fill before the glyphs would flash the number
        on a panel that presents each rectangle. Unchanged digits stay.
        """
        lcd = self.lcd
        advance = 5 * NUM_SCALE + NUM_SCALE
        gw = 5 * NUM_SCALE
        gh = 7 * NUM_SCALE
        for key, label, lo, hi, col, row, mode in GAUGES:
            _frac, _fill_w, value = gauge_read(key, values.get(key), lo, hi)
            number = shown_int(key, value)
            if number == self._num[key]:
                continue
            text = "%d" % number
            old = self._text[key] or ""
            x, y0 = cell_origin(col, row)
            y = y0 + NUM_DY
            n = len(text)
            if len(old) > n:
                n = len(old)
            i = 0
            while i < n:
                ch = text[i] if i < len(text) else ""
                prev = old[i] if i < len(old) else ""
                if ch != prev:
                    gx = x + i * advance
                    fill_rect(lcd, gx, y, gw, gh, COL_BG)
                    if ch:
                        draw_text(lcd, gx, y, ch, COL_NUM, NUM_SCALE)
                i += 1
            self._num[key] = number
            self._text[key] = text

    def _draw_fault(self, fault):
        fault = bool(fault)
        if fault == self._fault:
            return
        self._fault = fault
        if fault:
            fill_dot(self.lcd, 3, 3, 2, COL_ERR)
        else:
            fill_rect(self.lcd, 0, 0, 8, 8, COL_BG)


class Sweep(object):
    """Speed 0 to 120 to 80 to 0, with matching RPM, throttle, and coolant.

    The climb and the 120 km/h hold take rpm through 5400. The settle
    stage is already under that. Throttle and coolant staging match the
    graphics image the desk was running.
    """

    STAGES = (
        (4000, 0.0, 120.0, "accel"),
        (800, 120.0, 120.0, "boost_hold"),
        (1200, 120.0, 80.0, "settle"),
        (400, 80.0, 80.0, "hold"),
        (3500, 80.0, 0.0, "decel"),
    )

    def __init__(self):
        self.active = False
        self._t0 = 0

    def start(self, now):
        self.active = True
        self._t0 = now

    def step(self, now, out):
        """Write the current sample into out. False when the sweep is idle."""
        if not self.active:
            return False
        elapsed = _tdiff(now, self._t0)
        for dur, a, b, kind in self.STAGES:
            if elapsed < dur:
                u = 0.0 if dur == 0 else elapsed / float(dur)
                if kind != "hold":
                    u = u * u * (3.0 - 2.0 * u)
                speed = a + (b - a) * u
                self._fill(speed, kind, out)
                return True
            elapsed -= dur
        self.active = False
        self._fill(0.0, "decel", out)
        return True

    def _fill(self, speed, kind, out):
        if kind == "accel":
            tps = 50.0 + 1.7 * speed
            rpm = 800.0 + 42.0 * speed
            clt = 78.0 + 0.24 * speed
        elif kind == "boost_hold":
            tps = 220.0
            rpm = 800.0 + 42.0 * speed
            clt = 86.0
        elif kind == "settle" or kind == "hold":
            tps = 36.0 + 0.4 * (speed - 80.0)
            rpm = 800.0 + 28.0 * speed
            clt = 96.0
        else:
            tps = 0.0
            rpm = 800.0 + 22.0 * speed
            clt = 88.0 + 0.1 * speed
        out["spd"] = clamp(speed, SPEED_MIN, SPEED_MAX)
        out["rpm"] = clamp(rpm, RPM_MIN, RPM_MAX)
        out["tps"] = clamp(tps, TPS_MIN, TPS_MAX)
        out["clt"] = clamp(clt, CLT_MIN, CLT_MAX)
        out["brk"] = 0.0


def toggle_auto_sweep(now=None):
    """Flip auto-sweep and print one line. A running sweep is left alone."""
    global _auto_sweep_enabled
    _auto_sweep_enabled = not _auto_sweep_enabled
    if _auto_sweep_enabled:
        print("auto-sweep on")
    else:
        print("auto-sweep off")


def note_can_input():
    """Any received frame turns auto-sweep off until a double press.

    A live window only blocks the next start. After the bus goes quiet
    the idle timer would arm another cycle. One frame latches it off.
    """
    global _auto_sweep_enabled
    if not _auto_sweep_enabled:
        return
    _auto_sweep_enabled = False
    print("auto-sweep off")


def _begin_button_sweep(sweep, now=None):
    """Single press. Live CAN does not cut this run."""
    global _auto_sweep_run
    _auto_sweep_run = False
    if now is None:
        now = _ticks()
    sweep.start(now)


def _begin_auto_sweep(sweep, now):
    """Mark the run so a later live frame can end it."""
    global _auto_sweep_run
    _auto_sweep_run = True
    sweep.start(now)


def live_can(bus, last_rx_ms, now):
    """True when a CAN frame has arrived inside the fault window."""
    if bus is None or not last_rx_ms:
        return False
    gap = _tdiff(now, last_rx_ms)
    if gap < 0:
        return False
    return gap <= WATCHDOG_MS


def auto_sweep_due(now, present_t0, active, can_live, boot_armed, idle_since, enabled=True):
    """Return (start, boot_armed, idle_since).

    present_t0 is the first paint, not power-on. active suppresses a
    start. can_live suppresses a start while a frame is still inside the
    fault window. enabled is the latch: any received frame clears it, and
    a double press is what sets it again. After any sweep, idle_since
    counts 20 s of rest.
    """
    if not enabled:
        return False, False, None
    if active:
        return False, False, None
    if present_t0 is None or can_live:
        return False, boot_armed, idle_since
    if boot_armed:
        if _tdiff(now, present_t0) >= AUTO_SWEEP_BOOT_MS:
            return True, False, None
        return False, True, idle_since
    if idle_since is None:
        idle_since = now
    if _tdiff(now, idle_since) >= AUTO_SWEEP_IDLE_MS:
        return True, False, None
    return False, False, idle_since


def _cut_auto_sweep(sweep, bus, values, now, last_rx_ms):
    """Drain CAN during an auto sweep. One live frame ends that sweep."""
    global _auto_sweep_run
    if not _auto_sweep_run or sweep is None or not sweep.active:
        return last_rx_ms
    nrx = 0
    try:
        if bus is not None:
            nrx = pull_frames(bus, values)
    except Exception:
        nrx = 0
    if nrx:
        last_rx_ms = now
    if live_can(bus, last_rx_ms, now):
        sweep.active = False
        _auto_sweep_run = False
    return last_rx_ms


class ButtonWatch(object):
    """One press starts the bench sweep. A second press inside 320 ms toggles auto-sweep.

    The single press is held until that window passes. M5.update runs at
    most once per FRAME_MIN_MS. BtnA, Btn, and BtnPWR only.
    """

    def __init__(self, m5, btn, on_press=None, on_double=None):
        self.m5 = m5
        self.btn = btn
        self.on_press = on_press
        self.on_double = on_double
        self._last_poll = None
        self._pending = None

    def _click_count(self):
        btn = self.btn
        if btn is None:
            return 0
        count = 0
        if hasattr(btn, "wasClicked"):
            try:
                raw = btn.wasClicked()
            except Exception:
                raw = 0
            if raw is True:
                count = 1
            elif raw is False or raw is None:
                count = 0
            else:
                try:
                    count = int(raw)
                except Exception:
                    count = 1 if raw else 0
        if hasattr(btn, "wasDoubleClicked"):
            try:
                if btn.wasDoubleClicked() and count < 2:
                    count = 2
            except Exception:
                pass
        if count < 0:
            count = 0
        return count

    def _flush_single(self, now):
        pending = self._pending
        if pending is None:
            return
        gap = _tdiff(now, pending)
        if gap < 0 or gap > AUTO_SWEEP_DOUBLE_MS:
            self._pending = None
            if self.on_press is not None:
                self.on_press(now)

    def poll(self, now=None):
        if now is None:
            now = _ticks()
        last = self._last_poll
        if last is not None:
            gap = _tdiff(now, last)
            if 0 <= gap < FRAME_MIN_MS:
                return False
        self._last_poll = now
        try:
            self.m5.update()
        except Exception:
            pass
        self._flush_single(now)
        count = self._click_count()
        if count >= 2 or (
            count == 1
            and self._pending is not None
            and 0 <= _tdiff(now, self._pending) <= AUTO_SWEEP_DOUBLE_MS
        ):
            self._pending = None
            if self.on_double is not None:
                self.on_double(now)
            return True
        if count == 1:
            self._pending = now
            return True
        return False


def find_btn(m5):
    for name in ("BtnA", "Btn", "BtnPWR"):
        btn = getattr(m5, name, None)
        if btn is not None:
            return btn
    return None


def init_can():
    from base import ATOMCANBase

    return ATOMCANBase(
        0,
        (CAN_RX_PIN, CAN_TX_PIN),
        ATOMCANBase.LISTEN_ONLY,
        baudrate=CAN_BITRATE,
    )


def _payload(msg):
    if not msg:
        return None, None
    can_id = msg[0]
    data = None
    try:
        if len(msg) > 4 and not isinstance(msg[4], (int, bool)):
            data = msg[4]
    except Exception:
        data = None
    if data is None:
        try:
            last = msg[-1]
            if not isinstance(last, (int, bool)):
                data = last
        except Exception:
            data = None
    return can_id, data


def pull_frames(bus, values):
    """Drain queued CAN frames. timeout is always 0. At most 64 frames."""
    n = 0
    while n < 64:
        try:
            waiting = bus.any(0)
        except TypeError:
            waiting = bus.any()
        if not waiting:
            break
        try:
            msg = bus.recv(0, timeout=0)
        except TypeError:
            msg = bus.recv(timeout=0)
        if not msg:
            break
        can_id, data = _payload(msg)
        if data is None:
            break
        n += 1
        if n == 1:
            note_can_input()
        try:
            decoded = decode_frame(can_id, data)
        except Exception:
            decoded = None
        if decoded is not None:
            values[decoded[0]] = decoded[1]
        if can_id == ID_RPM and len(data) >= 5:
            values["brk"] = 1.0 if (data[4] & 0x01) else 0.0
    return n


def _boot_link():
    if gauge_now is None:
        print("gauge_now missing; gauges only")
        return None
    link = gauge_now.GaugeLink(channel=1, peer="ff:ff:ff:ff:ff:ff", period_ms=20)
    link.start()
    return link


def main():
    # Assigned when a sweep returns to rest. Without global, that write
    # makes the earlier read a local, and the first active sweep raises
    # UnboundLocalError before CAN, paint, or the next sample.
    global _auto_sweep_run
    import M5
    from M5 import Lcd

    M5.begin()
    face = GaugeFace(Lcd)
    sweep = Sweep()

    def _button_sweep(now):
        _begin_button_sweep(sweep, now)

    button = ButtonWatch(M5, find_btn(M5), _button_sweep, toggle_auto_sweep)
    link = _boot_link()
    print("sniffer gauges")
    if OTA_ENABLED:
        print("ota on")
    else:
        print("ota off")
    if _auto_sweep_enabled:
        print("auto-sweep on")
    else:
        print("auto-sweep off")

    values = {"spd": 0.0, "rpm": 800.0, "tps": 0.0, "clt": 70.0, "brk": 0.0}
    last_rx_ms = 0
    bus = None
    try:
        bus = init_can()
    except Exception:
        bus = None
    can_init_ms = 0
    present_t0 = None
    boot_armed = True
    idle_since = None
    loop_err_ms = 0
    sent = [None, None, None, None, None, None]

    now = _ticks()
    fault = bus is None or last_rx_ms == 0
    # Store the idle sample before the first paint so the worker is not
    # waiting on the panel, and is not still holding gauge_now's own idle.
    publish_changed(link, values, False, False, sent)
    face.paint(values, fault)

    while True:
        try:
            now = _ticks()
            if present_t0 is None:
                present_t0 = now
            button.poll(now)

            if sweep.active and _auto_sweep_run:
                last_rx_ms = _cut_auto_sweep(sweep, bus, values, now, last_rx_ms)

            if sweep.active:
                sweep.step(now, values)
                fault = False
                if not sweep.active:
                    _auto_sweep_run = False
                    idle_since = now
            else:
                if bus is None and (
                    can_init_ms == 0 or _tdiff(now, can_init_ms) >= CAN_INIT_MS
                ):
                    can_init_ms = now
                    try:
                        bus = init_can()
                    except Exception:
                        bus = None
                if bus is not None:
                    try:
                        nrx = pull_frames(bus, values)
                    except Exception:
                        nrx = 0
                        bus = None
                    if nrx:
                        last_rx_ms = now
                fault = bus is None or last_rx_ms == 0 or _tdiff(now, last_rx_ms) > WATCHDOG_MS

            can_live_now = live_can(bus, last_rx_ms, now)
            start_auto, boot_armed, idle_since = auto_sweep_due(
                now,
                present_t0,
                sweep.active,
                can_live_now,
                boot_armed,
                idle_since,
                _auto_sweep_enabled,
            )
            if start_auto:
                _begin_auto_sweep(sweep, now)
                sweep.step(now, values)
                fault = False
                print("auto-sweep")

            # Store before paint. The worker sends on its own 20 ms period
            # and does not wait for this paint. Unchanged samples are not
            # stored again.
            publish_changed(link, values, sweep.active, live_can(bus, last_rx_ms, now), sent)
            face.paint(values, fault)
            _sleep_ms(LOOP_MS)
        except Exception as exc:
            if loop_err_ms == 0 or _tdiff(_ticks(), loop_err_ms) >= 2000:
                loop_err_ms = _ticks()
                print("sniffer:", exc)
            _sleep_ms(LOOP_MS)


if __name__ == "__main__":
    main()
