# OpenTherm Thermostat for Wemos D1 Mini ESP32

_NOTE_: This project uses the OpenTherm shield and starts from the example PID-based implementation from [DIYLESS](https://diyless.com).

## Secrets management

Use a `secrets.h` header file in the Sketch directory to pass the WiFi SSID and password secrets. For example:

```cpp
#ifndef SECRETS_H
#define SECRETS_H

#define WIFI_SSID "MyWiFi"
#define WIFI_PASSWORD "MyPassword"

#endif
```

## Room temperature input

The thermostat has no sensor of its own. The room temperature must be pushed over HTTP (for example by Home Assistant):

```sh
curl -X POST -d "value=20.5" http://thermostat.home/room_temperature
```

Values must be numeric and within -10 to 40 °C; anything else is rejected with `400`.

**Failsafe:** if Home Assistant sends nothing (`/radiators`, `/floor`, `/room_temperature` or `/outdoor_temperature`) for 30 minutes, and after every boot until its first push, nothing heats, floor included. The PID is held in reset. `/metrics` exposes `failsafe`, `ha_contact_age_seconds` and `ch_active`. HA therefore pushes every 5 minutes, even when nothing has changed.

Room temperature and setpoint are only meaningful while a radiator is calling. With `/radiators` at 0, they're omitted from `/metrics` (Grafana shows a gap; HA's REST sensors read `unknown`), and the web UI shows `n/a`.

## Water temperature control (radiators + floor heating)

Two heat demands share one boiler:

- **Radiators** (first floor): on while `/radiators` is 1. HA sends 1 when any radiator valve is calling for heat; the valves do their own on/off. The leader room's temperature and setpoint (`/room_temperature`, `/room_setpoint`) only set the water temperature.
- **Floor heating** (ground floor, base load): on while `/floor` is 1 (HA mirrors the floor pump switch) and outdoor is below 16 °C. It's off at boot until HA has sent it.

**Neither heats while the failsafe is active**, so if HA stops sending data, nothing heats, floor included.

```
radiator curve = room setpoint + 1.3 × (room setpoint − outdoor) + 12    (+ P trim on the room error)
floor curve    = clamp(25 + 0.3 × (20 − outdoor) + floor offset, 25 °C, 40 °C)

radiators only → water = radiator curve + P
floor only     → water = floor curve
both           → water = max(radiator curve + P, floor curve)
water setpoint clamped to 25–60 °C
```

- The floor unit's thermostatic mixing head (~40 °C) caps the floor side whenever the radiators need hotter water. The floor curve's 40 °C maximum matches it.
- The **floor offset** (−5 to +10 °C, default 0) is set from Home Assistant (`input_number.floor_curve_offset`, pushed to `/floor_offset`). It isn't stored on the board: HA re-sends it every 5 minutes, so after a reboot it's 0 until HA's next push. `/metrics` exposes it as `floor_curve_offset`.
- The outdoor temperature is pushed to `/outdoor_temperature` (HA sends the Met.no forecast temperature every 5 minutes). If none has arrived for 2 hours, 0 °C is assumed.
- The P trim (Kp 7: 1 °C below setpoint → +7 °C water) only runs for radiator demand.
- The integral is disabled (Ki 0). The radiator valves end every call while the leader room is still slightly below setpoint, so the integral never saw negative error and just wound up to its +10 °C limit and stayed there. The valves do the room control; the +12 °C curve offset replaces the +10 °C boost it used to add, plus a little extra because one room warmed up too slowly even with it. Raise `curveOffset` if rooms warm up slowly in all weather, or `curveSlope` if only in cold weather.
- The 60 °C maximum trades some efficiency for faster warm-ups: above about 55 °C flow the return water is usually too warm for a condensing boiler to condense. The boiler's own CH maximum must also allow 60 °C.
- The water setpoint is sent to the boiler with fractional degrees (OpenTherm f8.8).
- `tools/plot_curves.py` plots both curves (plotly). Its constants mirror the firmware.

## CH water pressure

The boiler's water pressure is read over OpenTherm (data ID 18) every ~10 request cycles and shown in the web UI and as `ch_pressure_bar` in `/metrics`. If the boiler repeatedly rejects the request, the thermostat stops asking and reports `ch_pressure_supported 0`.

## WiFi reconnect

The ESP32's built-in auto-reconnect can give up after some disconnects (for example when an access point reboots for a nightly firmware update), leaving the board running but offline until power-cycled. A watchdog in `loop()` handles this:

- At boot it waits at most 20 s for WiFi, then starts anyway so the OpenTherm loop isn't held up; it keeps retrying in the background.
- While offline it reconnects every 30 s, joining the **strongest** access point for the SSID (not the first one found).
- If it's still offline after 10 minutes, it reboots. That doesn't change heating: HA can't reach the board while it's offline, so the failsafe turns heating off either way.
- After reconnecting it logs how long it was down and the driver's disconnect reason code. `/metrics` exposes `wifi_reconnects_total` (recoveries since boot).
- WiFi modem sleep is off (the board is mains powered).

## Logging (syslog)

Everything printed to serial is also sent as RFC 5424 syslog over UDP to `syslog.home:514` (an OpenTelemetry collector that forwards to Loki). Override the destination in `secrets.h` with `#define SYSLOG_HOST "..."` / `#define SYSLOG_PORT ...`. Sending is fire-and-forget: if the collector or DNS is unavailable, lines are dropped and nothing blocks. Timestamps come from NTP (`pool.ntp.org`).

## HTTP endpoints

| Endpoint | Purpose |
|---|---|
| `/` | Web UI |
| `/metrics` | Prometheus-style metrics |
| `/room_temperature` | Set current room temperature (`value=<°C>`) |
| `/room_setpoint` | Set target room temperature (`value=<°C>`, clamped to 0–30) |
| `/outdoor_temperature` | Set outdoor temperature for the heating curve (`value=<°C>`, -40 to 50) |
| `/floor` | Enable/disable the floor heating base load (`value=0\|1`) |
| `/floor_offset` | Set the floor curve offset (`value=<°C>`, -5 to 10) |
| `/radiators` | Radiator demand from HA (`value=0\|1`: any valve calling for heat) |
| `/status` | Set mode bitmask (`value=<0-255>`; bit 2 = cooling; bit 0 is ignored, radiator demand comes from `/radiators`) |
| `/reset` | Reset PID state |
| `/ch_temp` | Set boiler water setpoint manually (overwritten by the PID on its next step) |
| `/msg` | Send a raw OpenTherm message (debug) |
