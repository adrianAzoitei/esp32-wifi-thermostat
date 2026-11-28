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

**Failsafe:** if no room temperature arrives for 30 minutes (and after every boot, until the first one arrives), the thermostat stops requesting central heating and holds the PID in reset. `/metrics` exposes `failsafe`, `ch_active` and `room_temperature_age_seconds`. The sender therefore needs to push at least every 30 minutes, even when the value hasn't changed.

## Water temperature control (weather compensation)

While heating, the boiler water setpoint is:

```
heating curve = room setpoint + 1.0 × (room setpoint − outdoor temperature)
water setpoint = clamp(heating curve + PI trim on the room error, 25 °C, 55 °C)
```

- The outdoor temperature is pushed to `/outdoor_temperature` (Home Assistant sends the Met.no forecast temperature every 5 minutes). If none has arrived for 2 hours, 0 °C is assumed.
- The PI trim (Kp 5, Ki 0.002, integral limited to ±10 °C) only runs while heating; its learned value is kept while CH is off.
- The 55 °C maximum keeps the return water cool enough for a condensing boiler to condense.
- CH switches off at setpoint + 0.3 °C and back on at setpoint − 0.3 °C, so the boiler can keep running at a low temperature rather than cycling.

## CH water pressure

The boiler's water pressure is read over OpenTherm (data ID 18) every ~10 request cycles and shown in the web UI and as `ch_pressure_bar` in `/metrics`. If the boiler repeatedly rejects the request, the thermostat stops asking and reports `ch_pressure_supported 0`.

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
| `/status` | Set mode bitmask (`value=<0-255>`; bit 0 = CH enabled, bit 2 = cooling) |
| `/hysteresis` | Toggle hysteresis on/off |
| `/reset` | Reset PID state |
| `/ch_temp` | Set boiler water setpoint manually (overwritten by the PID on its next step) |
| `/msg` | Send a raw OpenTherm message (debug) |
