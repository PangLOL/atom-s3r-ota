"""ESP-NOW gauge sender for the Atom S3R dashboard loop.

Drop this file next to the existing main.py. It does not draw, and it does
not import or replace the Sonic dashboard. If the espnow module or the radio
is unavailable, start() and tick() return False and the dashboard keeps running.

The on-air payload is the 16-byte packet in packet/PACKET.md. Channel and peer
must match the P4 receiver. Default is channel 1 and the broadcast peer.

tick() is safe to call from the dashboard present loop. It stores the latest
sample and does not need to be the thing that puts the packet on the air.
After start() brings the radio up on the caller thread, a _thread worker
sends from that snapshot every period_ms (floor 20 ms) so the radio period
is not tied to Atom UI fps. If the worker cannot start, tick() keeps the
previous in-loop send path so TX is not lost.
"""

import struct
import time

try:
    import binascii
except ImportError:
    binascii = None

GL_MAGIC0 = 0x47
GL_MAGIC1 = 0x4C
GL_VERSION = 1
GL_FLAG_LIVE_CAN = 0x01
GL_PACKET_SIZE = 16
GL_CHANNEL_DEFAULT = 1
GL_BROADCAST = "ff:ff:ff:ff:ff:ff"

# MicroPython's struct has pack/unpack but not Struct.
_BODY_FMT = "<BBBBHHHBbBB"
_CRC_FMT = "<H"

# Dashboard idle defaults, used until the first tick().
_IDLE_SPEED = 0
_IDLE_RPM = 800


def crc16(data):
    """CRC-16/CCITT-FALSE over data. Check: crc16(b'123456789') == 0x29B1."""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def parse_mac(text):
    if isinstance(text, (bytes, bytearray)) and len(text) == 6:
        return bytes(text)
    if binascii is None:
        raise ValueError("binascii missing")
    hexed = str(text).replace(":", "").replace("-", "").strip()
    raw = binascii.unhexlify(hexed)
    if len(raw) != 6:
        raise ValueError("peer MAC must be 6 bytes")
    return raw


def _clamp_int(value, lo, hi):
    if value is None:
        value = 0
    try:
        value = int(round(float(value)))
    except (TypeError, ValueError):
        value = 0
    if value < lo:
        return lo
    if value > hi:
        return hi
    return value


def encode(seq, speed_kph, rpm, tps_pct=0, coolant_c=0, brake=False, live_can=False):
    """Return a 16-byte packet. seq is masked to uint16."""
    flags = GL_FLAG_LIVE_CAN if live_can else 0
    body = struct.pack(
        _BODY_FMT,
        GL_MAGIC0,
        GL_MAGIC1,
        GL_VERSION,
        flags,
        seq & 0xFFFF,
        _clamp_int(speed_kph, 0, 400),
        _clamp_int(rpm, 0, 20000),
        _clamp_int(tps_pct, 0, 100),
        _clamp_int(coolant_c, -40, 125),
        1 if brake else 0,
        0,
    )
    return body + struct.pack(_CRC_FMT, crc16(body))


def decode(packet):
    """Return a dict, or None if the magic, version, size, or CRC is wrong."""
    if packet is None or len(packet) < GL_PACKET_SIZE:
        return None
    raw = bytes(packet[:GL_PACKET_SIZE])
    if raw[0] != GL_MAGIC0 or raw[1] != GL_MAGIC1 or raw[2] != GL_VERSION:
        return None
    if crc16(raw[:14]) != struct.unpack_from(_CRC_FMT, raw, 14)[0]:
        return None
    magic0, magic1, version, flags, seq, speed, rpm, tps, coolant, brake, reserved = struct.unpack_from(_BODY_FMT, raw, 0)
    return {
        "version": version,
        "flags": flags,
        "live_can": bool(flags & GL_FLAG_LIVE_CAN),
        "seq": seq,
        "speed_kph": speed,
        "rpm": rpm,
        "tps_pct": tps,
        "coolant_c": coolant,
        "brake": bool(brake),
        "reserved": reserved,
    }


def sample_packet():
    """Fixed vector used by the host-side CRC test."""
    return encode(1, 88, 3200, 15, 90, False, True)


def _sleep_ms(ms):
    if ms <= 0:
        return
    try:
        time.sleep_ms(ms)
    except AttributeError:
        time.sleep(ms / 1000.0)


class GaugeLink(object):
    def __init__(self, channel=GL_CHANNEL_DEFAULT, peer=GL_BROADCAST, period_ms=20):
        self.channel = int(channel)
        self.peer_text = peer
        self.period_ms = 20 if period_ms < 20 else int(period_ms)
        self._peer = None
        self._esp = None
        self._buf = bytearray(GL_PACKET_SIZE)
        self._seq = 0
        self._active = False
        self._next_send = 0
        self._next_retry = 0
        self._warned = {}
        self.tx_ok = 0
        self.tx_fail = 0
        # One-tuple snapshot: replaced as a whole so the worker can read it
        # without a lock. (speed, rpm, tps, coolant, brake, live_can)
        self._sample = (_IDLE_SPEED, _IDLE_RPM, 0, 0, False, False)
        self._worker_on = False

    def _warn(self, key, message):
        if self._warned.get(key):
            return
        self._warned[key] = True
        print("gauge_now:", message)

    def _store_sample(self, speed_kph, rpm, tps_pct, coolant_c, brake, live_can):
        # Single assignment of a new tuple: the worker sees either the old
        # snapshot or the new one, never a torn mix of fields.
        self._sample = (speed_kph, rpm, tps_pct, coolant_c, brake, live_can)

    def _send_snapshot(self):
        """Encode and send the current snapshot. Used by the worker, or by
        tick() when the worker is not running. No prints on the success path."""
        sample = self._sample
        packet = encode(
            self._seq,
            sample[0],
            sample[1],
            sample[2],
            sample[3],
            sample[4],
            sample[5],
        )
        self._buf[:] = packet
        ok = self._esp.send(self._peer, self._buf, False)
        if ok:
            self._seq = (self._seq + 1) & 0xFFFF
            self.tx_ok += 1
            return True
        self.tx_fail += 1
        return False

    def _worker(self):
        # Do not feed or disable the overlay WDT from this thread. The main
        # loop already feeds it. Do not print in the period loop: a USB print
        # can stall the sender.
        try:
            while self._worker_on and self._active:
                t0 = time.ticks_ms()
                try:
                    if self._esp is not None and self._peer is not None:
                        self._send_snapshot()
                except Exception as exc:
                    self.tx_fail += 1
                    self._warn("worker", "send failed (%s)" % exc)
                elapsed = time.ticks_diff(time.ticks_ms(), t0)
                _sleep_ms(self.period_ms - elapsed)
        except Exception:
            pass
        finally:
            # If the worker exits, tick() must resume in-loop sends.
            self._worker_on = False

    def _start_worker(self):
        if self._worker_on:
            return True
        try:
            import _thread
            self._worker_on = True
            _thread.start_new_thread(self._worker, ())
            return True
        except Exception:
            self._worker_on = False
            return False

    def start(self):
        """Bring up STA + ESP-NOW on this thread, then try to spawn the sender.

        Never raises. Returns True when sending can work. WLAN / ESP-NOW init
        stays on the caller (main) thread.
        """
        if self._active:
            return True
        try:
            import network
            import espnow
        except ImportError as exc:
            self._warn("import", "espnow unavailable (%s); dashboard continues" % exc)
            return False
        try:
            if hasattr(network.WLAN, "IF_STA"):
                sta = network.WLAN(network.WLAN.IF_STA)
            else:
                sta = network.WLAN(network.STA_IF)
            if not sta.active():
                sta.active(True)
            pm_none = getattr(sta, "PM_NONE", None)
            if pm_none is not None:
                try:
                    sta.config(pm=pm_none)
                except Exception as exc:
                    self._warn("pm", "pm config skipped (%s)" % exc)
            connected = False
            try:
                connected = bool(sta.isconnected())
            except Exception:
                connected = False
            if not connected:
                try:
                    sta.disconnect()
                except Exception:
                    pass
                try:
                    sta.config(channel=self.channel)
                except Exception as exc:
                    self._warn("channel", "channel config skipped (%s)" % exc)
            peer = parse_mac(self.peer_text)
            link = espnow.ESPNow()
            link.active(True)
            try:
                link.add_peer(peer)
            except OSError as exc:
                text = str(exc)
                if "EXIST" not in text:
                    raise
            self._peer = peer
            self._esp = link
            self._active = True
            print("gauge_now: tx ready ch %s peer %s" % (self.channel, self.peer_text))
            # If this fails, tick() keeps the in-loop send path. No raise.
            self._start_worker()
            return True
        except Exception as exc:
            self._active = False
            self._esp = None
            self._worker_on = False
            self._warn("start", "start failed (%s); dashboard continues" % exc)
            return False

    def tick(self, speed_kph, rpm, tps_pct=0, coolant_c=0, brake=False, live_can=False):
        """Store the latest sample. Send only if the worker is not running.

        Never raises. When the worker is running this only updates the
        snapshot and returns False (the worker owns espnow.send). When the
        worker is not running, this keeps the previous period-gated in-loop
        send path as a fallback.
        """
        try:
            self._store_sample(speed_kph, rpm, tps_pct, coolant_c, brake, live_can)
            now = time.ticks_ms()
            if not self._active:
                if time.ticks_diff(now, self._next_retry) >= 0:
                    self._next_retry = time.ticks_add(now, 2000)
                    self.start()
                if not self._active:
                    return False
            if self._worker_on:
                return False
            if time.ticks_diff(now, self._next_send) < 0:
                return False
            ok = self._send_snapshot()
            self._next_send = time.ticks_add(now, self.period_ms)
            return ok
        except Exception as exc:
            self.tx_fail += 1
            self._warn("tick", "send failed (%s)" % exc)
            return False


def self_test():
    packet = sample_packet()
    decoded = decode(packet)
    print(packet.hex(), decoded)
    return decoded is not None and decoded["speed_kph"] == 88 and decoded["rpm"] == 3200
