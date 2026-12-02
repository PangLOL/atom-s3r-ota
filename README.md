# Atom S3R CAN sniffer

Slim firmware for the M5Stack Atom S3R. The panel is the old 2×2 gauge
set — RPM, speed, throttle, coolant — on black, with labels. There is
no Sonic, no scenery, no ring HUD, and no boost drawing.

`gauge_now.py` sends the 16-byte `GL` ESP-NOW packet on Wi-Fi channel 1
to `ff:ff:ff:ff:ff:ff`. A worker transmits about every 20 ms from the
latest sample. The panel paint does not start a send and does not wait
on one.

`OTA_ENABLED` and `BOOST_VFX` are false. `version.json` is the published
playfield payload and is intentionally unchanged. Do not merge this
onto `main` and do not treat it as an OTA update.

## USB flash, later

A desk flash writes these two files and no others:

- `main.py`
- `gauge_now.py`

`pixidx.bin` is not required. Do not overwrite `secrets.py`, `boot.py`,
or `ota_client.py`.

With no CAN frames, auto-sweep starts 10 seconds after the gauges are
up, then again 20 seconds after each run returns to rest. Any received
CAN frame turns auto-sweep off until a double press turns it back on.
A single press still runs a bench sweep to the end. `preview/gauge_band_128.png`
is the 80 km/h hold of that sweep, at the panel's 128×128 pixels.
