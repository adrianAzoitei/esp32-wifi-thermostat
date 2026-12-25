/*
 Name:		esp32_wifi_thermostat.ino
 Author:	DIYLESS
*/
#include <WiFi.h>
#include <WiFiClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <WiFiUdp.h>
#include "time.h"

#include "secrets.h"
#include "RingBuffer.h"
#include <OpenTherm.h>

const char* ssid = WIFI_SSID;
const char* password = WIFI_PASSWORD;

// Syslog destination (OTel collector -> Loki). Override in secrets.h if needed.
#ifndef SYSLOG_HOST
#define SYSLOG_HOST "syslog.home"
#endif
#ifndef SYSLOG_PORT
#define SYSLOG_PORT 514
#endif

// Collector IP, resolved by a background task so a slow DNS lookup never blocks the
// OpenTherm loop (the boiler expects a message about every second). 0 = not resolved.
volatile uint32_t syslog_ip = 0;

void syslogResolveTask(void* param) {
    for (;;) {
        IPAddress ip;
        bool ok = WiFi.status() == WL_CONNECTED && WiFi.hostByName(SYSLOG_HOST, ip) == 1;
        if (ok) syslog_ip = (uint32_t)ip;
        // Re-resolve hourly in case the record changes; retry sooner while it fails
        vTaskDelay(pdMS_TO_TICKS(ok ? 60UL * 60UL * 1000UL : 60UL * 1000UL));
    }
}

// Print sink that writes everything to Serial and also sends each complete line as an
// RFC 5424 syslog message over UDP. Fire-and-forget: lines are dropped (never queued or
// blocking) while WiFi, DNS or the collector are unavailable.
class SyslogTee : public Print {
public:
    size_t write(uint8_t c) override {
        Serial.write(c);
        if (c == '\n') {
            sendLine();
        } else if (c != '\r' && len < sizeof(buf) - 1) {
            buf[len++] = (char)c;
        }
        return 1;
    }

private:
    char buf[256];
    size_t len = 0;
    WiFiUDP udp;

    static int severityFor(const char* msg) {
        // syslog severities: 4 = warning, 6 = informational
        if (strstr(msg, "FAILSAFE") || strstr(msg, "Invalid response") || strstr(msg, "Bad request") ||
            strstr(msg, "Failed") || strstr(msg, "not supported")) return 4;
        return 6;
    }

    void sendLine() {
        buf[len] = '\0';
        uint32_t ip = syslog_ip;
        if (len > 0 && ip != 0 && WiFi.status() == WL_CONNECTED) {
            char ts[24] = "-";  // RFC 5424 NILVALUE until NTP has synced
            time_t now = time(nullptr);
            if (now > 1700000000) {
                struct tm tm;
                gmtime_r(&now, &tm);
                strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
            }
            // PRI = facility user (1) * 8 + severity
            if (udp.beginPacket(IPAddress(ip), SYSLOG_PORT)) {
                udp.printf("<%d>1 %s thermostat thermostat - - - %s", 8 + severityFor(buf), ts, buf);
                udp.endPacket();
            }
        }
        len = 0;
    }
};

SyslogTee Log;

// WiFi watchdog. The ESP32 core's own auto-reconnect can give up after some disconnects (e.g. the
// access point rebooting for a firmware update), leaving the board running but offline until it's
// power-cycled. checkWifi() (called every second from loop()) retries and, as a last resort, reboots.
const unsigned long wifiBootWaitMs = 20UL * 1000UL;          // max wait for WiFi in setup()
const unsigned long wifiRetryMs = 30UL * 1000UL;             // retry connecting this often while offline
const unsigned long wifiRebootMs = 10UL * 60UL * 1000UL;     // still offline after this -> reboot

volatile uint8_t wifi_disconnect_reason = 0;  // last reason code from the WiFi driver (set in its event task)
bool wifi_lost = false;
unsigned long wifi_lost_ms = 0;
unsigned long wifi_retry_ms = 0;
unsigned long wifi_reconnects = 0;
bool mdns_started = false;

void startMdns() {
    if (!mdns_started && MDNS.begin("thermostat")) {
        mdns_started = true;
        Log.println("MDNS responder started");
    }
}

void beginWifi() {
    // Scan all channels and join the strongest access point for the SSID, instead of the first one
    // found (which can be a distant AP with a weak signal).
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.begin(ssid, password);
}

void checkWifi() {
    unsigned long now = millis();
    if (WiFi.status() == WL_CONNECTED) {
        if (wifi_lost) {
            wifi_lost = false;
            wifi_reconnects++;
            // Logged after reconnecting, so it reaches syslog (lines are dropped while offline)
            Log.println("WiFi reconnected after " + String((now - wifi_lost_ms) / 1000) + " s (disconnect reason "
                + String(wifi_disconnect_reason) + "), IP " + WiFi.localIP().toString() + ", RSSI "
                + String(WiFi.RSSI()) + " dBm");
        }
        startMdns();
        return;
    }
    if (!wifi_lost) {
        wifi_lost = true;
        wifi_lost_ms = now;
        wifi_retry_ms = now;
        Log.println("WiFi connection lost (reason " + String(wifi_disconnect_reason) + ")");
        return;
    }
    if (now - wifi_lost_ms >= wifiRebootMs) {
        // Heating is unaffected by the reboot itself: HA can't reach the board while it's offline, so
        // the failsafe would turn heating off anyway; after the reboot it stays off until HA pushes again.
        Log.println("WiFi still down after " + String(wifiRebootMs / 60000) + " min, rebooting");
        delay(100);
        ESP.restart();
    }
    if (now - wifi_retry_ms >= wifiRetryMs) {
        wifi_retry_ms = now;
        Log.println("WiFi still down, reconnecting");
        WiFi.disconnect();
        beginWifi();
    }
}

//Master OpenTherm Shield pins configuration
const int OT_IN_PIN = 21;  //4 for ESP8266 (D2), 21 for ESP32
const int OT_OUT_PIN = 22; //5 for ESP8266 (D1), 22 for ESP32

// Room temperature input validation, and the failsafe: if Home Assistant hasn't sent anything
// (radiators, floor, room or outdoor temperature) for 30 min, nothing heats.
const float minRoomTemp = -10.0;  // reject room temperature readings outside this range
const float maxRoomTemp = 40.0;
const unsigned long haStaleMs = 30UL * 60UL * 1000UL;

// Outdoor temperature (POST /outdoor_temperature) drives the heating curve (weather compensation)
const float minOutdoorTemp = -40.0;  // reject outdoor readings outside this range
const float maxOutdoorTemp = 50.0;
const unsigned long outdoorTempStaleMs = 2UL * 60UL * 60UL * 1000UL;  // older than 2 h -> use fallback
const float fallbackOutdoorTemp = 0.0;  // assumed outdoor temp when none is fresh (conservative winter value)

// Radiator heating curve (first floor, poorly insulated -> steeper):
// base water temp = room setpoint + curveSlope * (room setpoint - outdoor) + curveOffset
// e.g. setpoint 20, slope 1.3, offset 12: outdoor 10 -> 45 C, outdoor 2 -> 55.4 C, outdoor -5 -> 60 C (capped)
const float curveSlope = 1.3;
const float curveOffset = 12.0;  // replaces the old integral's +10 C boost, plus a bit for slow-warming rooms

// Floor heating curve (ground floor, gentler):
// floorCurveBase + floorCurveSlope * (20 - outdoor) + floor_curve_offset, clamped to floorMinWater..floorMaxWater.
// e.g. offset 0: outdoor 10 -> 28 C, 2 -> 30.4 C, -5 -> 32.5 C; offset +5: 33 / 35.4 / 37.5 C.
// The floor unit's thermostatic mixing head (~40 C) caps the floor side when radiators need more,
// so floorMaxWater matches it: higher would only heat the boiler loop, not the floor.
const float floorCurveBase = 25.0;
const float floorCurveSlope = 0.3;
const float floorMinWater = 25.0;
const float floorMaxWater = 40.0;
// Floor curve offset, set from Home Assistant (POST /floor_offset). Not stored on the board: HA
// sends it with its regular 5-minute push, so after a reboot it's 0 until HA's next push.
const float floorOffsetMin = -5.0;
const float floorOffsetMax = 10.0;
float floor_curve_offset = 0.0;
const float floorOutdoorCutoff = 16.0;  // no floor demand at or above this outdoor temperature

// Controller runs every 30 s: curve + PI trim on the room temperature error
const unsigned long pidIntervalMs = 30UL * 1000UL;

OpenTherm ot(OT_IN_PIN, OT_OUT_PIN);
WebServer server(80);

const char HTTP_HEAD_BEGIN[] PROGMEM = "<!DOCTYPE html><html lang=\"en\"><head><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\"/><title>{v}</title>";
const char HTTP_STYLE[] PROGMEM = "<style>\
body {text-align:center;font-family:verdana;}\
tr:nth-child(odd) {background-color:#eee;}\
td{text-align:center;}\
.s{position:relative;display:inline-block;width:48px;height:16px;top:1px;}\
.s input{display:none;padding:0px;margin:0px;}\
.sl{position:absolute;cursor:pointer;top:0;left:0;right:0;bottom:0;background-color:#ccc;-webkit-transition:.4s;transition:.4s;border-radius:16px;}\
.sl:before{position:absolute;content:\"\";height:14px;width:14px;left:4px;bottom:1px;background-color:white;-webkit-transition:.4s;transition:.4s;border-radius:50%;}\
input:checked + .sl{background-color:#2196F3;}\
input.e:checked + .sl{background-color:red;}\
input:focus + .sl{box-shadow:0 0 1px #2196F3;}\
input:checked + .sl:before{-webkit-transform:translateX(26px);-ms-transform:translateX(26px);transform:translateX(26px);}\
.p {border:1px solid #2196F3;position:relative;}\
.p div{background-color:#2196F3;}\
.p span{position:absolute;width:100%;height:100%;top:0;left:0;}\
</style>";

const char HTTP_SCRIPT_VARS[] PROGMEM = "var drag=false,clickY,moveY=0,lastMoveY=0,room_setpoint=0;";
const char HTTP_SCRIPT_START_DRAG[] PROGMEM = "function startDrag(t){t.preventDefault(),drag=true,clickY=\"touchstart\"===t.type?t.changedTouches[0].clientY:t.clientY;}";
const char HTTP_SCRIPT_DO_DRAG[] PROGMEM = "function doDrag(e){if(e.preventDefault(),drag){var t=\"touchmove\"===e.type?e.changedTouches[0].clientY:e.clientY;moveY=Math.round(lastMoveY+(t-clickY));var o=parseInt(document.getElementById(\"roomL\").getAttribute(\"y1\"));moveY>0?moveY>286-o&&(moveY=286-o):moveY<186-o&&(moveY=186-o),document.getElementById(\"roomSp\").setAttribute(\"transform\",\"translate(0, \"+moveY+\")\"),room_setpoint=(286-o-moveY)/4+5,document.getElementById(\"roomTxt\").textContent=room_setpoint+\" \\u2103\";}}";
const char HTTP_SCRIPT_STOP_DRAG[] PROGMEM = "function stopDrag(e){if(e.preventDefault(),drag){drag=!1,lastMoveY=moveY;document.getElementById('info').innerHTML = document.getElementById('info').innerHTML;attachEvents(0);var t = new XMLHttpRequest;t.open(\"POST\", \"/room_setpoint\", !0), t.setRequestHeader(\"Content-type\", \"application/x-www-form-urlencoded\"), t.send(\"value=\" + room_setpoint)}}";
const char HTTP_SCRIPT_SEND_STATUS[] PROGMEM = "function sendStatus(){for(var e=document.getElementsByTagName(\"input\"),t=0,n=0;n<e.length;n++)if(e[n].checked){var a=parseInt(e[n].id);a>=0&&a<=7&&(t|=1<<a)}var s=new XMLHttpRequest;s.open(\"POST\",\"/status\",!0),s.setRequestHeader(\"Content-type\",\"application/x-www-form-urlencoded\"),s.send(\"value=\"+t)}";
const char HTTP_SCRIPT_ATTACH_EVENTS[] PROGMEM = "function attachEvents(reset){if(reset){lastMoveY=0;} for(var t=document.getElementsByTagName(\"input\"),e=0;e<t.length;e++)t[e].addEventListener(\"change\",sendStatus);var n=document.getElementById(\"roomT\");n.addEventListener(\"touchstart\",startDrag,!1),n.addEventListener(\"touchmove\",doDrag,!1),n.addEventListener(\"touchend\",stopDrag,!1),n.addEventListener(\"touchcancel\",stopDrag,!1)}";
const char HTTP_SCRIPT_UPDATE[] PROGMEM = "window.setInterval(\"update()\", 3000);function update(){if (drag) return;var xhr=new XMLHttpRequest();xhr.open(\"GET\", \"/info\", true);xhr.onreadystatechange = function () {if (drag || xhr.readyState != XMLHttpRequest.DONE || xhr.status != 200) return;document.getElementById('info').innerHTML=xhr.responseText;room_setpoint=parseFloat(document.getElementById('rsp').value);attachEvents(1);};xhr.setRequestHeader(\"Content-type\",\"application/x-www-form-urlencoded\");xhr.send();}"; //\"value=\"+room_setpoint

const char HTTP_HEAD_END[] PROGMEM = "</head><body onload=\"attachEvents(1)\"><div style=\"text-align:left;display:inline-block;\">";
const char HTTP_END[] PROGMEM = "</div></body></html>";
const char HTTP_INFO[] PROGMEM = "<table width=\"100%\">\
<tr><th>Radiators calling</th><td><label class=\"s\"><input type=\"checkbox\" disabled {s} /><div class=\"sl\"></div></label></td></tr>\
<tr><th>Cooling</th><td><label class=\"s\"><input type=\"checkbox\" id=\"2\" {c} /><div class=\"sl\"></div></label></td></tr>\
<tr><th>Failsafe (stale room temp)</th><td><label class=\"s\"><input class=\"e\" type=\"checkbox\" disabled {f} /><div class=\"sl\"></div></label></td></tr>\
<tr><th>Floor heating</th><td><label class=\"s\"><input type=\"checkbox\" disabled {fl} /><div class=\"sl\"></div></label></td></tr>\
<tr><th>Fault</th><td><label class=\"s\"><input class=\"e\" type=\"checkbox\" disabled {0} /><div class=\"sl\"></div></label></td></tr>\
<tr><th>Diagnostic</th><td><label class=\"s\"><input class=\"e\" type=\"checkbox\" disabled {6} /><div class=\"sl\"></div></label></td></tr>\
<tr><th>CH temperature</th><td><div class=\"p\"><div style=\"width:{t}%\">&nbsp;</div><span>{t} &#8451;</span></div></td></tr>\
<tr><th>Relative Modulation Level</th><td width=\"86px\"><div class=\"p\"><div style=\"width:{m}%\">&nbsp;</div><span>{m} %</span></div></td></tr>\
<tr><th>CH Water Pressure</th><td><div class=\"p\"><div style=\"width:{pw}%\">&nbsp;</div><span>{pv}</span></div></td></tr>\
<tr><th>Room Temperature</th><td><div class=\"p\"><div style=\"width:{rp}%\">&nbsp;</div><span>{r} &#8451;</span></div></td></tr>\
</table><input type=\"hidden\" id=\"rsp\" value=\"{rsp}\"/>";


OpenThermMessageID requests[] = {
  OpenThermMessageID::Status,
  OpenThermMessageID::TSet,
  OpenThermMessageID::Tboiler,
  OpenThermMessageID::RelModLevel,
  OpenThermMessageID::CHPressure,  // polled every pressurePollCycles cycles, dropped if unsupported
};
const byte requests_count = sizeof(requests) / sizeof(requests[0]);

#define MASTER_STATUS_CH_ENABLED 0x1
// 0x2 was "direct bluetooth sensor"; BLE support was removed and the bit is now ignored
#define MASTER_STATUS_COOLING_ENABLED 0x4

uint8_t CoolingEnabled = 0;

uint8_t boiler_status = 0;
float ch_temperature = 0;
float ch_setpoint = 0;
float room_setpoint = 18;

// Room temperature is pushed over HTTP (POST /room_temperature)
float room_temperature = 18;
unsigned long room_temperature_ms = 0;     // millis() of last accepted reading
bool room_temperature_received = false;    // false until the first reading after boot
bool failsafe = false;                     // true while HA has been silent for haStaleMs; nothing heats

// Last contact from Home Assistant (any of /radiators, /floor, /room_temperature, /outdoor_temperature)
unsigned long ha_contact_ms = 0;
bool ha_contact_received = false;          // false until HA's first push after boot

// Radiator demand (POST /radiators): set by HA when any radiator valve is calling for heat.
// While false, the room temperature/setpoint are "not applicable" (omitted from /metrics).
bool radiators_requested = false;
float modulation_level = 0;

// CH water pressure (OpenTherm ID 18). Not every boiler implements it.
float ch_pressure = 0;
bool ch_pressure_valid = false;        // true once the boiler has answered with a pressure
bool pressure_supported = true;        // set false after repeated "unknown data id" answers
uint8_t pressure_failures = 0;
const uint8_t pressureMaxFailures = 3;
const unsigned long pressurePollCycles = 10;  // pressure changes slowly; poll every 10th cycle
unsigned long ot_cycle = 0;                   // completed OpenTherm request cycles
unsigned long marked_min = 0;

// Outdoor temperature state
float outdoor_temperature = fallbackOutdoorTemp;
unsigned long outdoor_temperature_ms = 0;
bool outdoor_temperature_received = false;

// Floor heating enabled (POST /floor, mirrors HA's floor pump switch). Off until HA pushes it.
bool floor_enabled = false;

// PI trim on top of the heating curve (units: water C per room C, per room C*s)
float Kp = 7.0;          // 1 C below setpoint -> +7 C water
// Integral disabled: the valves end every radiator call while the room is still slightly below
// setpoint, so the PI never sees negative error and the integral could only wind up to +maxTrimI
// and stay there. The valves do the room control; curve + P is enough for the water temperature.
float Ki = 0.0;          // was 0.002 (1 C below setpoint for 1 h -> +7.2 C water)
float Kd = 0.0;          // derivative unused: room temperature changes too slowly to help
const float maxTrimI = 10.0;  // integral term limited to +/- this many C
float P = 0.0;
float I = 0.0;
float D = 0.0;
float curve = 0.0;       // last heating-curve base value (for metrics)

float output = 0.0;

float integral = 0.0;
float prev_room_temperature = 0.0;
bool pid_initialized = false;  // false -> next PID step skips the derivative (no previous sample)

const float minWaterTemp = 25.0;  // lowest useful flow temp while heating (only sent while CH is active)
const float maxWaterTemp = 60.0;  // above ~55 C flow the boiler mostly stops condensing; allowed for faster warm-ups

unsigned long ts = 0;      // last 1 s housekeeping tick
unsigned long pid_ts = 0;  // last PID step

RingBuffer<ChartItem, 300> chart_items;
byte req_idx = 0;
ChartItem* curr_item = NULL;

void IRAM_ATTR handleInterrupt() {
    ot.handleInterrupt();
}

bool isValidRoomTemperature(float t) {
    return !isnan(t) && t >= minRoomTemp && t <= maxRoomTemp;
}

void setRoomTemperature(float t) {
    room_temperature = t;
    room_temperature_ms = millis();
    room_temperature_received = true;
}

// Milliseconds since the last accepted room temperature reading, or ULONG_MAX if none since boot.
unsigned long roomTemperatureAgeMs() {
    return room_temperature_received ? millis() - room_temperature_ms : ULONG_MAX;
}

void markHaContact() {
    ha_contact_ms = millis();
    ha_contact_received = true;
}

// Milliseconds since Home Assistant last pushed anything, or ULONG_MAX if nothing since boot.
unsigned long haContactAgeMs() {
    return ha_contact_received ? millis() - ha_contact_ms : ULONG_MAX;
}

bool isValidOutdoorTemperature(float t) {
    return !isnan(t) && t >= minOutdoorTemp && t <= maxOutdoorTemp;
}

void setOutdoorTemperature(float t) {
    outdoor_temperature = t;
    outdoor_temperature_ms = millis();
    outdoor_temperature_received = true;
}

unsigned long outdoorTemperatureAgeMs() {
    return outdoor_temperature_received ? millis() - outdoor_temperature_ms : ULONG_MAX;
}

// True when a fresh outdoor temperature is available; otherwise the curve uses fallbackOutdoorTemp.
bool outdoorTemperatureFresh() {
    return outdoorTemperatureAgeMs() <= outdoorTempStaleMs;
}

// Outdoor temperature used by the curves: the latest pushed value, or the fallback when stale
float effectiveOutdoorTemperature() {
    return outdoorTemperatureFresh() ? outdoor_temperature : fallbackOutdoorTemp;
}

float heatingCurve(float setpoint) {
    return setpoint + curveSlope * (setpoint - effectiveOutdoorTemperature()) + curveOffset;
}

float floorCurve() {
    float t = floorCurveBase + floorCurveSlope * (20.0f - effectiveOutdoorTemperature()) + floor_curve_offset;
    return constrain(t, floorMinWater, floorMaxWater);
}

// Heat demands. Both are blocked by the failsafe: if HA goes silent, nothing heats.
bool radiatorDemand() {
    return radiators_requested && !failsafe;  // HA: any radiator valve calling for heat
}

bool floorDemand() {
    // floor_enabled mirrors HA's floor pump switch; it defaults to off until HA has pushed it
    return floor_enabled && !failsafe && effectiveOutdoorTemperature() < floorOutdoorCutoff;
}

bool chActive() {
    return radiatorDemand() || floorDemand();
}

void resetPid() {
    P = 0.0;
    I = 0.0;
    D = 0.0;
    integral = 0.0;
    pid_initialized = false;
}

// Water setpoint = heating curve (from outdoor temp) + PI trim on the room error, clamped.
// Only called while CH is active, so the integral only learns from real heating periods.
float computeBoilerWaterSetpoint(float setpoint, float roomTemp, float dt) {

    float error = setpoint - roomTemp;  // positive = room too cold
    curve = heatingCurve(setpoint);

    // Derivative on measurement (not error), so a setpoint change doesn't cause a spike
    float derivative = pid_initialized ? -(roomTemp - prev_room_temperature) / dt : 0.0f;
    prev_room_temperature = roomTemp;
    pid_initialized = true;

    P = Kp * error;
    D = Kd * derivative;

    // Anti-windup: don't integrate further into a limit the output is already pinned at
    float unclamped = curve + P + Ki * integral + D;
    bool pushingHigh = unclamped >= maxWaterTemp && error > 0;
    bool pushingLow = unclamped <= minWaterTemp && error < 0;
    if (!pushingHigh && !pushingLow) {
        integral += error * dt;
    }
    if (Ki > 0) {
        integral = constrain(integral, -maxTrimI / Ki, maxTrimI / Ki);
    }
    I = Ki * integral;

    output = constrain(curve + P + I + D, minWaterTemp, maxWaterTemp);

    Log.println("room setpoint:" + String(setpoint) + " room temperature=" + String(roomTemp)
        + " outdoor=" + (outdoorTemperatureFresh() ? String(outdoor_temperature) : String("n/a"))
        + " curve=" + String(curve) + " P=" + String(P) + " I=" + String(I) + " D=" + String(D)
        + " boiler setpoint=" + String(output));

    return output;
}


// Parses request arg `name` as a float. Returns false if missing, empty, or not entirely numeric
// (String::toFloat() silently returns 0 for garbage, which would e.g. set the room temp to 0 °C).
bool parseFloatArg(const char* name, float& out) {
    if (!server.hasArg(name)) return false;
    String s = server.arg(name);
    s.trim();
    if (s.isEmpty()) return false;
    char* end;
    float v = strtof(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || isnan(v) || isinf(v)) return false;
    out = v;
    return true;
}

bool parseIntArg(const char* name, long& out) {
    if (!server.hasArg(name)) return false;
    String s = server.arg(name);
    s.trim();
    if (s.isEmpty()) return false;
    char* end;
    long v = strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0') return false;
    out = v;
    return true;
}

void sendBadRequest(const String& msg) {
    Log.println(">>> Bad request on " + server.uri() + ": " + msg);
    server.send(400, "text/plain", msg);
}

void handleNotFound() {
    digitalWrite(BUILTIN_LED, 1);
    String message = "File Not Found\n\n";
    message += "URI: ";
    message += server.uri();
    message += "\nMethod: ";
    message += (server.method() == HTTP_GET) ? "GET" : "POST";
    message += "\nArguments: ";
    message += server.args();
    message += "\n";
    for (uint8_t i = 0; i < server.args(); i++) {
        message += " " + server.argName(i) + ": " + server.arg(i) + "\n";
    }
    server.send(404, "text/plain", message);
    digitalWrite(BUILTIN_LED, 0);
}

String getInfo() {
    unsigned long timestamp = millis();
    char uptime[32];
    unsigned long secs = timestamp / 1000, mins = secs / 60;
    unsigned int hours = mins / 60, days = hours / 24;
    timestamp -= secs * 1000;
    secs -= mins * 60;
    mins -= hours * 60;
    hours -= days * 24;
    sprintf(uptime, "%dd %02d:%02d:%02d", (byte)days, (byte)hours, (byte)mins, (byte)secs);

    String page = FPSTR(HTTP_INFO);
    page.replace("{0}", bitRead(boiler_status, 0) ? "checked=\"checked\"" : "");
    page.replace("{s}", radiators_requested ? "checked=\"checked\"" : "");
    page.replace("{c}", CoolingEnabled ? "checked=\"checked\"" : "");
    page.replace("{fl}", floorDemand() ? "checked=\"checked\"" : "");
    page.replace("{f}", failsafe ? "checked=\"checked\"" : "");
    page.replace("{6}", bitRead(boiler_status, 6) ? "checked=\"checked\"" : "");

    page.replace("{t}", String(ch_temperature));
    page.replace("{m}", String(modulation_level));
    // Pressure bar: 0-3 bar full scale (typical sealed system runs 1-2 bar)
    page.replace("{pw}", String(ch_pressure_valid ? constrain(ch_pressure / 3.0f * 100.0f, 0.0f, 100.0f) : 0.0f));
    page.replace("{pv}", ch_pressure_valid ? String(ch_pressure) + " bar"
                                          : String(pressure_supported ? "waiting..." : "not supported"));
    // Room temperature only means something while a radiator is calling (it's the leader room)
    page.replace("{r}", radiators_requested ? String(room_temperature) : String("n/a"));
    page.replace("{rp}", String(radiators_requested ? constrain(room_temperature * 4, 0.0f, 100.0f) : 0.0f));  // bar width %, 25 °C = full
    page.replace("{rsp}", String(room_setpoint));
    page.replace("{u}", uptime);
    return page;
}

void handleInfo() {
    Log.println(">>> Info request");
    if (server.hasArg("value"))
    {
        float t;
        if (!parseFloatArg("value", t)) {
            sendBadRequest("value must be a number");
            return;
        }
        Log.println(">>> Room Setpoint request: " + String(t));
        updateRoomSetpointRequest(t);
    }
    server.send(200, "text/html", getInfo() + getChart());
}

void handleRoot() {
    String page = FPSTR(HTTP_HEAD_BEGIN);
    page.replace("{v}", "Wi-Fi Thermostat");
    page += FPSTR(HTTP_STYLE);
    page += "<script>";
    page += FPSTR(HTTP_SCRIPT_VARS);
    page += FPSTR(HTTP_SCRIPT_START_DRAG);
    page += FPSTR(HTTP_SCRIPT_DO_DRAG);
    page += FPSTR(HTTP_SCRIPT_STOP_DRAG);
    page += FPSTR(HTTP_SCRIPT_SEND_STATUS);
    page += FPSTR(HTTP_SCRIPT_ATTACH_EVENTS);
    page += FPSTR(HTTP_SCRIPT_UPDATE);
    page += "</script>";
    page += FPSTR(HTTP_HEAD_END);
    page += F("<h1>Wi-Fi Thermostat</h1><div id=\"info\">");
    page += getInfo() + getChart();
    page += F("</div>");
    page += FPSTR(HTTP_END);
    server.send(200, "text/html", page);
}

void handleMessage() {
    byte type = server.arg("type").toInt() ? 1 : 0;
    byte id = server.arg("id").toInt();
    unsigned int data = server.arg("data").toInt();
    unsigned long msg = ot.buildRequest((OpenThermMessageType)type, (OpenThermMessageID)id, data);
    unsigned long response = ot.sendRequest(msg);
    Log.println("Msg: type=" + String(type) + ", id=" + String(id) + ", data=" + String(data) + " Req: " + String(msg) + " Resp: " + String(response));
    server.send(200, "text/html", String(response));
}

void updateStatus(byte status) {
    // Bit 0 (CH) is ignored: radiator demand comes only from Home Assistant (POST /radiators)
    CoolingEnabled = (status & MASTER_STATUS_COOLING_ENABLED) ? 1 : 0;
}

void handleStatus() {
    long value;
    if (!parseIntArg("value", value) || value < 0 || value > 255) {
        sendBadRequest("value must be an integer bitmask 0-255");
        return;
    }
    byte status = (byte)value;
    Log.println(">>> Status request: " + String(status, BIN));
    updateStatus(status);
    server.send(200, "text/html", String("ok"));
}

void handleMetrics() {
    unsigned long age = roomTemperatureAgeMs();
    unsigned long haAge = haContactAgeMs();
    String response = "";
    // Report 0 while CH is inactive: the TSet still sent to the boiler is irrelevant then
    response += "boiler_setpoint " + String(chActive() ? ch_setpoint : 0.0f) + "\n";
    response += "boiler_temperature " + String(ch_temperature) + "\n";
    response += "modulation_level " + String(modulation_level) + "\n";
    // Only reported once the boiler has answered, so graphs don't dip to 0 bar
    if (ch_pressure_valid) response += "ch_pressure_bar " + String(ch_pressure) + "\n";
    response += "ch_pressure_supported " + String(pressure_supported ? 1 : 0) + "\n";
    // Room values (leader room) only exist while a radiator is calling; omitted otherwise, so
    // Grafana shows a gap and HA's REST sensors read "unknown"
    if (radiators_requested) {
        response += "room_setpoint " + String(room_setpoint) + "\n";
        response += "room_temperature " + String(room_temperature) + "\n";
        response += "heating_curve_setpoint " + String(heatingCurve(room_setpoint)) + "\n";
    }
    response += "room_temperature_age_seconds " + String(age == ULONG_MAX ? -1L : (long)(age / 1000)) + "\n";
    response += "ha_contact_age_seconds " + String(haAge == ULONG_MAX ? -1L : (long)(haAge / 1000)) + "\n";
    unsigned long oage = outdoorTemperatureAgeMs();
    response += "outdoor_temperature " + String(outdoor_temperature) + "\n";
    response += "outdoor_temperature_age_seconds " + String(oage == ULONG_MAX ? -1L : (long)(oage / 1000)) + "\n";
    response += "weather_compensation_active " + String(outdoorTemperatureFresh() ? 1 : 0) + "\n";
    response += "boiler_status " + String(boiler_status) + "\n";
    response += "ch_enabled " + String(radiators_requested ? 1 : 0) + "\n";  // HA "Central Heating Enabled" sensor
    response += "ch_active " + String(chActive() ? 1 : 0) + "\n";
    response += "radiator_demand " + String(radiatorDemand() ? 1 : 0) + "\n";
    response += "floor_enabled " + String(floor_enabled ? 1 : 0) + "\n";
    response += "floor_demand " + String(floorDemand() ? 1 : 0) + "\n";
    response += "floor_curve_setpoint " + String(floorCurve()) + "\n";
    response += "floor_curve_offset " + String(floor_curve_offset) + "\n";
    response += "failsafe " + String(failsafe ? 1 : 0) + "\n";
    response += "pid_p " + String(P) + "\n";
    response += "pid_i " + String(I) + "\n";
    response += "pid_d " + String(D) + "\n";
    response += "pid_output " + String(output) + "\n";
    // Board health (the board lives in a closed wall box). The ESP32's internal sensor is
    // uncalibrated (offset of several degrees between chips): use it for trends, not absolutes.
    response += "board_chip_temperature_celsius " + String(temperatureRead()) + "\n";
    response += "wifi_rssi_dbm " + String(WiFi.RSSI()) + "\n";
    response += "wifi_reconnects_total " + String(wifi_reconnects) + "\n";  // WiFi recoveries since boot
    response += "uptime_seconds " + String(millis() / 1000) + "\n";

    server.send(200, "text/plain", response);
}

void resetErrors() {
  resetPid();
  server.send(200, "text/html", String("ok"));
}

void updateCHTempRequest(float t) {
    if (t < 0) t = 0;
    if (t > 100) t = 100;
    ch_setpoint = t;
}

void handleCHTemp() {
    float t;
    if (!parseFloatArg("value", t)) {
        sendBadRequest("value must be a number");
        return;
    }
    Log.println(">>> CH Temp request: " + String(t));
    updateCHTempRequest(t);
    server.send(200, "text/html", String("ok"));
}

void addChTemperature(String& out, char* buf)
{
    int i = 0;
    byte prev = 0;
    out += F("<rect x=\"0\" y=\"72\" width=\"100%\" height=\"100\" fill=\"#f4c63d\" fill-opacity=\"0.2\"/>");
    out += F("<path stroke=\"#f4c63d\" fill=\"#f4c63d\" fill-opacity=\"0.5\" d=\"M0,172 L0,172");
    for (i = 0; i < chart_items.getCount(); i++) {
        ChartItem* item = chart_items.peek(i);
        if (item->ch_temperature != prev) {
            sprintf(buf, ",%d,%d,%d,%d", i, 172 - prev, i, 172 - item->ch_temperature);
            prev = item->ch_temperature;
            out += buf;
        }
    }
    sprintf(buf, ",%d,%d,%d,%d,0,%d", i, 172 - prev, i, 172, 172);
    out += buf;
    out += "\" />";
}

void addModulation(String& out, char* buf)
{
    int i = 0;
    byte prev = 0;
    //out += "<rect x=\"0\" y=\"72\" width=\"100%\" height=\"100\" fill=\"#d17905\" fill-opacity=\"0.2\"/>";
    out += F("<path stroke=\"#f05b4f\" stroke-opacity=\"0.5\" fill=\"#d17905\" fill-opacity=\"0.2\" d=\"M0,172 L0,172");
    for (i = 0; i < chart_items.getCount(); i++) {
        ChartItem* item = chart_items.peek(i);
        if (item->modulation != prev) {
            sprintf(buf, ",%d,%d,%d,%d", i, 172 - prev, i, 172 - item->modulation);
            prev = item->modulation;
            out += buf;
        }
    }
    sprintf(buf, ",%d,%d,%d,%d,0,%d", i, 172 - prev, i, 172, 172);
    out += buf;
    out += "\" />";
}

void updateRoomSetpointRequest(float t) {
    if (t < 0) t = 0;
    if (t > 30) t = 30;
    room_setpoint = t;
}

void handleRoomSetpoint() {
    float t;
    if (!parseFloatArg("value", t)) {
        sendBadRequest("value must be a number");
        return;
    }
    Log.println(">>> Room Setpoint request: " + String(t));
    updateRoomSetpointRequest(t);
    server.send(200, "text/html", String("ok"));
}

void handleRoomTemperature() {
    float t;
    if (!parseFloatArg("value", t)) {
        sendBadRequest("value must be a number");
        return;
    }
    if (!isValidRoomTemperature(t)) {
        sendBadRequest("value out of range (" + String(minRoomTemp) + " to " + String(maxRoomTemp) + ")");
        return;
    }
    Log.println(">>> Room temperature updated: " + String(t));
    setRoomTemperature(t);
    markHaContact();
    server.send(200, "text/html", String("ok"));
}

void handleRadiators() {
    long value;
    if (!parseIntArg("value", value) || (value != 0 && value != 1)) {
        sendBadRequest("value must be 0 or 1");
        return;
    }
    if ((value == 1) != radiators_requested) {
        Log.println(String(">>> Radiators ") + (value == 1 ? "calling for heat" : "idle"));
    }
    radiators_requested = value == 1;
    markHaContact();
    server.send(200, "text/html", String("ok"));
}

void handleFloor() {
    long value;
    if (!parseIntArg("value", value) || (value != 0 && value != 1)) {
        sendBadRequest("value must be 0 or 1");
        return;
    }
    if ((value == 1) != floor_enabled) {
        Log.println(String(">>> Floor heating ") + (value == 1 ? "enabled" : "disabled"));
    }
    floor_enabled = value == 1;
    markHaContact();
    server.send(200, "text/html", String("ok"));
}

void handleFloorOffset() {
    float t;
    if (!parseFloatArg("value", t)) {
        sendBadRequest("value must be a number");
        return;
    }
    if (t < floorOffsetMin || t > floorOffsetMax) {
        sendBadRequest("value out of range (" + String(floorOffsetMin) + " to " + String(floorOffsetMax) + ")");
        return;
    }
    if (t != floor_curve_offset) {
        Log.println(">>> Floor curve offset: " + String(floor_curve_offset) + " -> " + String(t));
    }
    floor_curve_offset = t;
    markHaContact();
    server.send(200, "text/html", String("ok"));
}

void handleOutdoorTemperature() {
    float t;
    if (!parseFloatArg("value", t)) {
        sendBadRequest("value must be a number");
        return;
    }
    if (!isValidOutdoorTemperature(t)) {
        sendBadRequest("value out of range (" + String(minOutdoorTemp) + " to " + String(maxOutdoorTemp) + ")");
        return;
    }
    Log.println(">>> Outdoor temperature updated: " + String(t));
    setOutdoorTemperature(t);
    markHaContact();
    server.send(200, "text/html", String("ok"));
}

uint16_t getTChartValue(uint8_t t)
{
    float v = t / 10.0 - 5;
    v *= 4;
    return uint16_t(v);
}

void addRoomTemperature(String& out, char* buf)
{
    int i = 0;
    byte prev = 0;
    out += "<rect x=\"0\" y=\"186\" width=\"100%\" height=\"100\" fill=\"#59922b\" fill-opacity=\"0.2\"/>";
    out += F("<path stroke=\"#59922b\" fill=\"#59922b\"  fill-opacity=\"0.5\" d=\"M0,286 L0,286");
    for (i = 0; i < chart_items.getCount(); i++) {
        ChartItem* item = chart_items.peek(i);
        if (item->room_temperature != prev) {
            if (!prev) prev = item->room_temperature;
            sprintf(buf, ",%d,%d,%d,%d", i, 286 - getTChartValue(prev), i, 286 - getTChartValue(item->room_temperature));
            prev = item->room_temperature;
            out += buf;
        }
    }
    sprintf(buf, ",%d,%d,%d,%d,0,%d", i, 286 - getTChartValue(prev), i, 286, 286);
    out += buf;
    out += "\" />";
}

void addRoomSetpoint(String& out, char* buf)
{
    out += "<g id=\"roomSp\">";
    float sp = uint16_t((room_setpoint - 5) * 4);
    uint16_t spPos = 286 - sp;
    out += "<line id=\"roomL\" x1=\"0\" y1=\"" + String(spPos) + "\" x2=\"300\" y2=\"" + String(spPos) + "\" stroke=\"#453D3F\" stroke-dasharray=\"2,2\"/>";
    out += "<text id=\"roomTxt\" x=\"140\" y=\"" + String(spPos - 4) + "\" fill=\"#453D3F\" font-size=\"1.2em\" font-weight=\"bold\">" + String(room_setpoint) + " &#8451;</text>";
    out += "</g>";
}

String getChart() {
    String out = "";
    char buf[30];
    out += F("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 300 300\" onmousemove=\"doDrag(evt)\" onmouseup=\"stopDrag(evt)\" onmouseleave=\"stopDrag(evt)\">");
    out += F("<rect width=\"100%\" height=\"100%\" fill=\"white\" stroke=\"#eee\" />");
    out += F("<g stroke=\"none\" fill=\"#aaa\" font-size=\"10\">");

    byte bits[] = { 3,1,2 };
    String colors[] = { "#d17905", "#f05b4f", "#0544d3" };
    String titles[] = { "Flame", "Central Heating", "Domestic Hot Water" };
    int i;
    byte prev;
    for (byte b = 0; b < 3; b++) {
        int y = 10 + b * 24;
        prev = 0;
        out += "<rect x=\"0\" y=\"" + String(y - 10) + "\" width=\"100%\" height=\"10\" fill=\"" + colors[b] + "\" fill-opacity=\"0.2\"/>";
        out += "<path stroke=\"" + colors[b] + "\" fill=\"" + colors[b] + "\" d=\"M0," + String(y) + " L0," + String(y);
        for (i = 0; i < chart_items.getCount(); i++) {
            ChartItem* item = chart_items.peek(i);
            byte val = bitRead(item->status, bits[b]);
            if (val != prev) {
                sprintf(buf, ",%d,%d,%d,%d", i, y - (prev ? 10 : 0), i, y - (val ? 10 : 0));
                prev = val;
                out += buf;
            }
        }
        sprintf(buf, ",%d,%d,%d,%d,0,%d", i, y - (prev ? 10 : 0), i, y, y);
        out += buf;

        out += "\" />";
        out += "<text x=\"0\" y=\"" + String(y + 10) + "\" fill=\"" + colors[b] + "\">" + titles[b] + "</text>";

    }


    out += "<g id=\"chT\" onmousedown=\"startDrag(evt)\">";
    addChTemperature(out, buf);
    addModulation(out, buf);
    //CH SP
    /*
    out += "<g id=\"chSp\">";
    byte sp = (requests[set_ch_temp_req_idx] & 0xFFFF) / 256.0;
    byte spPos = 172 - sp;
    out += "<line id=\"chL\" x1=\"0\" y1=\"" + String(spPos) + "\" x2=\"300\" y2=\"" + String(spPos) + "\" stroke=\"#f05b4f\" stroke-dasharray=\"2,2\"/>";
    out += "<text id=\"chTxt\" x=\"140\" y=\"" + String(spPos - 4) + "\" fill=\"#f05b4f\">" + String(sp) + " &#8451;</text>";
    out += "</g>";
    */
    out += "</g>";
    out += F("<text x=\"0\" y=\"182\">");
    out += F("<tspan fill=\"#f4c63d\">CH Temp</tspan>");
    out += F("<tspan fill=\"#d17905\">/Modulation</tspan>");
    out += "</text>";


    out += "<g id=\"roomT\" onmousedown=\"startDrag(evt)\">";
    addRoomTemperature(out, buf);
    addRoomSetpoint(out, buf);
    out += "</g>";
    out += F("<text x=\"0\" y=\"296\" fill=\"#59922b\">Room Temperature</text>");


    out += "</g>";

    //Time grid
    out += "<g stroke = \"black\" stroke-dasharray=\"4,8\" stroke-opacity=\"0.2\">";
    for (i = 0; i < chart_items.getCount(); i++) {
        ChartItem* item = chart_items.peek(i);
        if (item->marked) {
            out += "<line x1=\"" + String(i) + "\" y1=\"0\" x2=\"" + String(i) + "\" y2=\"300\" />";
        }
    }
    out += "</g>";

    out += "</svg>";
    return out;
}

void handleChart() {
    Log.println(">>> Chart request");
    server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    server.sendHeader("Pragma", "no-cache");
    server.sendHeader("Expires", "-1");
    server.send(200, "image/svg+xml", getChart());
}


void setup(void) {
    pinMode(BUILTIN_LED, OUTPUT);
    digitalWrite(BUILTIN_LED, 0);
    Serial.begin(115200);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);  // mains powered: no modem sleep, for a more reliable connection
    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
        wifi_disconnect_reason = info.wifi_sta_disconnected.reason;
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    beginWifi();
    Log.println("");

    // Wait for the connection, but not forever: the OpenTherm loop must start (the boiler expects a
    // message about every second). If WiFi isn't up yet, checkWifi() keeps retrying from loop().
    unsigned long wifi_wait_start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - wifi_wait_start < wifiBootWaitMs) {
        delay(500);
        Log.print(".");
    }

    Log.println("");
    if (WiFi.status() == WL_CONNECTED) {
        Log.print("Connected to ");
        Log.println(ssid);
        Log.print("IP address: ");
        Log.println(WiFi.localIP());
        startMdns();
    } else {
        Log.println("WiFi not connected yet, continuing; will keep retrying");
        wifi_lost = true;
        wifi_lost_ms = millis();
        wifi_retry_ms = wifi_lost_ms;
    }

    // UTC time for syslog timestamps (SNTP syncs in the background)
    configTime(0, 0, "pool.ntp.org");
    // Resolve the syslog collector off the main loop
    xTaskCreate(syslogResolveTask, "syslog-dns", 4096, NULL, 1, NULL);

    server.on("/", handleRoot);
    server.on("/info", handleInfo);
    server.on("/chart.svg", handleChart);
    server.on("/msg", handleMessage);
    server.on("/status", handleStatus);
    server.on("/metrics", handleMetrics);
    server.on("/reset", resetErrors);
    server.on("/ch_temp", handleCHTemp);
    server.on("/room_setpoint", handleRoomSetpoint);
    server.on("/room_temperature", handleRoomTemperature);
    server.on("/outdoor_temperature", handleOutdoorTemperature);
    server.on("/floor", handleFloor);
    server.on("/radiators", handleRadiators);
    server.on("/floor_offset", handleFloorOffset);
    server.on("/test", []() {
        server.send(200, "text/plain", "this works as well");
        });

    server.onNotFound(handleNotFound);

    server.begin();
    Log.println("HTTP server started");

    ot.begin(handleInterrupt, processResponse);
    marked_min = millis() / 60000;

    // Starts in failsafe (CH off) until the first room temperature is POSTed to /room_temperature
    updateFailsafe();
    ts = millis();
    pid_ts = ts;
}


void processResponse(unsigned long response, OpenThermResponseStatus status) {
    if (!ot.isValidResponse(response)) {
        byte bad_id = (response >> 16) & 0xFF;
        // The boiler answered (not a timeout) but rejected the pressure request -> likely unsupported
        if (response != 0 && (OpenThermMessageID)bad_id == OpenThermMessageID::CHPressure && pressure_supported) {
            if (++pressure_failures >= pressureMaxFailures) {
                pressure_supported = false;
                ch_pressure_valid = false;
                Log.println("CH pressure (OpenTherm ID 18) not supported by this boiler; no longer requesting it");
                return;
            }
        }
        Log.println("Invalid response: " + String(response, HEX) + ", status=" + OpenTherm::statusToString(ot.getLastResponseStatus()));
        return;
    }
    if (curr_item == NULL) {
        Log.println("Failed to process response: " + String(response, HEX));
        return;
    }
    float t;
    byte id = (response >> 16 & 0xFF);
    switch ((OpenThermMessageID)id)
    {
    case OpenThermMessageID::Status:
        boiler_status = response & 0xFF;
        curr_item->status = boiler_status;
        Log.println("Boiler status: " + String(boiler_status, BIN));
        break;
    case OpenThermMessageID::TSet:
        t = (response & 0xFFFF) / 256.0;
        updateCHTempRequest(t);
        Log.println("Set CH temp: " + String(t));
        break;
    case OpenThermMessageID::Tboiler:
        ch_temperature = (response & 0xFFFF) / 256.0;
        curr_item->ch_temperature = ch_temperature;
        Log.println("CH temp: " + String(ch_temperature));
        break;
    case OpenThermMessageID::RelModLevel:
        modulation_level = (response & 0xFFFF) / 256.0;
        curr_item->modulation = modulation_level;
        Log.println("Modulation level: " + String(modulation_level));
        break;
    case OpenThermMessageID::CHPressure:
        ch_pressure = ot.getFloat(response);
        ch_pressure_valid = true;
        pressure_failures = 0;
        Log.println("CH pressure: " + String(ch_pressure) + " bar");
        break;
    default:
        Log.println("Response: " + String(response, HEX) + ", id=" + String(id));
    }
}

void clearItem(ChartItem* item)
{
    item->status = 0;
    item->ch_temperature = 0;
    item->room_temperature = 0;
    item->modulation = 0;
}

unsigned int buildRequest(byte req_idx)
{
    uint16_t status;
    OpenThermMessageID id = requests[req_idx];
    switch (id)
    {
    case OpenThermMessageID::Status:
        status = 0;
        if (chActive()) status |= MASTER_STATUS_CH_ENABLED;
        status <<= 8;
        return ot.buildRequest(OpenThermMessageType::READ, OpenThermMessageID::Status, status);
    case OpenThermMessageID::TSet:
        // f8.8 fixed point: send fractional degrees too, not just whole ones
        return ot.buildRequest(OpenThermMessageType::WRITE, OpenThermMessageID::TSet, (uint16_t)(ch_setpoint * 256.0f));
    case OpenThermMessageID::Tboiler:
        return ot.buildRequest(OpenThermMessageType::READ, OpenThermMessageID::Tboiler, 0);
    case OpenThermMessageID::RelModLevel:
        return ot.buildRequest(OpenThermMessageType::READ, OpenThermMessageID::RelModLevel, 0);
    case OpenThermMessageID::CHPressure:
        return ot.buildRequest(OpenThermMessageType::READ, OpenThermMessageID::CHPressure, 0);
    }
    return 0;
}

uint8_t normalizeTemperatureForChart(float t)
{
    if (t < 5) t = 5;
    if (t > 30) t = 30;
    return uint8_t(t * 10);
}


void handleOpenTherm() {
    if (ot.isReady()) {
        if (curr_item == NULL || (req_idx == 0)) {
            curr_item = chart_items.push();
            clearItem(curr_item);
            curr_item->room_temperature = normalizeTemperatureForChart(room_temperature);
            unsigned long min = millis() / 60000;
            if (min > marked_min) {
                marked_min = min;
                curr_item->marked = true;
            }
            else {
                curr_item->marked = false;
            }
        }
        if (curr_item == NULL) return;

        // Pressure is only requested every pressurePollCycles cycles, and not at all once unsupported
        if (requests[req_idx] == OpenThermMessageID::CHPressure &&
            (!pressure_supported || ot_cycle % pressurePollCycles != 0)) {
            req_idx++;
        }
        if (req_idx < requests_count) {
            unsigned int request = buildRequest(req_idx);
            ot.sendRequestAync(request);
            //Log.println("Request: " + String(request, HEX));
            req_idx++;
        }
        if (req_idx >= requests_count) {
            req_idx = 0;  // next call starts a new cycle (and chart item)
            ot_cycle++;
        }
    }
    ot.process();
}

// Enters failsafe when Home Assistant hasn't pushed anything for haStaleMs (or nothing since boot).
// While in failsafe neither radiators nor floor heat (no CH-enable bit) and the PID is held in reset.
void updateFailsafe() {
    bool stale = haContactAgeMs() > haStaleMs;
    if (stale == failsafe) return;
    failsafe = stale;
    if (failsafe) {
        Log.println("FAILSAFE: no data from Home Assistant, all heating forced off");
        resetPid();
    } else {
        Log.println("Failsafe cleared: Home Assistant is sending data again");
        pid_ts = millis() - pidIntervalMs;  // run the PID on the next tick
    }
}

void loop(void) {
    handleOpenTherm();
    server.handleClient();

    static int lastDemand = -1;
    unsigned long now = millis();
    if (now - ts >= 1000) {
        ts = now;
        updateFailsafe();
        checkWifi();
    }
    bool rad = radiatorDemand();
    bool floorOn = floorDemand();
    int demand = (rad ? 2 : 0) | (floorOn ? 1 : 0);
    if (demand != lastDemand) {
        // Demand changed (e.g. CH just switched on, or radiators joined the floor):
        // compute a fresh water setpoint right away
        if (demand != 0) pid_ts = now - pidIntervalMs;
        Log.println(String("Heat demand: radiators=") + (rad ? "on" : "off") + " floor=" + (floorOn ? "on" : "off"));
        lastDemand = demand;
    }
    if (demand != 0 && now - pid_ts >= pidIntervalMs) {
        // Cap dt so a long gap (e.g. leaving failsafe) can't dump a huge step into the integral
        float dt = min(now - pid_ts, pidIntervalMs) / 1000.0;
        pid_ts = now;
        if (rad) {
            // The PI only runs for radiator demand, so its integral learns only from radiator periods
            float radSetpoint = computeBoilerWaterSetpoint(room_setpoint, room_temperature, dt);
            ch_setpoint = floorOn ? max(radSetpoint, floorCurve()) : radSetpoint;
        } else {
            ch_setpoint = floorCurve();
            Log.println("floor only: outdoor=" + String(effectiveOutdoorTemperature())
                + " floor curve=" + String(ch_setpoint) + " boiler setpoint=" + String(ch_setpoint));
        }
    }
}
