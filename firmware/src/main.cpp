// RIKA Bridge
// Replaces the firenet stick: talks the stove's USB-CDC text protocol and offers a
// local HTTP API (for Loxone) instead of the RIKA cloud.
//
// Protocol (reconstructed from stove firmware 2.29):
//   stick -> stove : GET_CDCDEVICE_VERSION=0; bl_version=..; app_version=..; app_revision=..; cdc_device=..;
//   stove -> stick : GET_CDCDEVICE_VERSION_FINISHED
//   stick -> stove : POST_CDCDEVICE_STATUS
//   stove -> stick : POST_CDCDEVICE_STATUS=0;\n 12 ints, 7 strings (ssid hex for type 3, wpa2 = WLAN key)
//   stick -> stove : GET_CONTROLS=<0|1>; name=value; ...   (0 = register + full refresh, 1 = apply)
//   stick -> stove : GET_SENSORS=0; name=0; ...
//   stick -> stove : GET_REVISION=<rssi>; controls=<rev>; sensors=0;   (poll)
//   stick -> stove : TRANSFER_COMPLETED
//   stove -> stick : POST_CONTROLS=0; name=value; ...  or  POST_SENSORS=0; name=value; ...
// Messages have no terminator: the stove takes one byte per handler call and processes the
// message ~100 calls after the last byte. Only ONE command per received buffer is executed,
// so our messages must never run into each other (length-dependent pause, see config.h).

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <math.h>
#if __has_include("config.h")
#include "config.h"
#else
#include "config.example.h"
#endif

// Interfaces (all optional, set in config.h): Modbus TCP, MQTT, HTTP API
#ifndef HTTP_API_ENABLE
#define HTTP_API_ENABLE 0  // 1 = web server with status page and /api/... (needs API_KEY)
#endif
#ifndef MQTT_ENABLE
#define MQTT_ENABLE 0
#endif
#ifndef MQTT_HOST
#define MQTT_HOST ""
#endif
#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif
#ifndef MQTT_USER
#define MQTT_USER ""
#endif
#ifndef MQTT_PASS
#define MQTT_PASS ""
#endif
#ifndef MQTT_PREFIX
#define MQTT_PREFIX "rika"
#endif
#ifndef WIFI_TX_POWER_START
#define WIFI_TX_POWER_START WIFI_POWER_15dBm  // S3 only, see wifiBegin()
#endif

#if defined(BRIDGE_USB_DEVICE)
#include "USB.h"
#include "USBCDC.h"
#include "tusb.h"
static USBCDC usbLink;
#define LINK usbLink
#define LOG_SERIAL Serial
#if HTTP_API_ENABLE && !defined(BRIDGE_ALLOW_NO_KEY)
static_assert(sizeof(API_KEY) > 1, "Set API_KEY in include/config.h (copy of config.example.h) or build with -DBRIDGE_ALLOW_NO_KEY");
#endif
#else
#define LINK Serial
#endif

// ---------------------------------------------------------------------------
// Tables (positions are fixed by the stove firmware; names are only labels)
// ---------------------------------------------------------------------------
static const int NUM_CONTROLS = 38;
static const char *const CONTROL_NAMES[NUM_CONTROLS] = {
    "revision", "onOff", "operatingMode", "heatingPower", "targetTemperature",
    "bakeTemperature", "ecoMode",
    "heatingTimeMon1", "heatingTimeMon2", "heatingTimeTue1", "heatingTimeTue2",
    "heatingTimeWed1", "heatingTimeWed2", "heatingTimeThu1", "heatingTimeThu2",
    "heatingTimeFri1", "heatingTimeFri2", "heatingTimeSat1", "heatingTimeSat2",
    "heatingTimeSun1", "heatingTimeSun2",
    "heatingTimesActiveForComfort", "setBackTemperature",
    "convectionFan1Active", "convectionFan1Level", "convectionFan1Area",
    "convectionFan2Active", "convectionFan2Level", "convectionFan2Area",
    "frostProtectionActive", "frostProtectionTemperature", "temperatureOffset",
    "RoomPowerRequest", "debug0", "debug1", "debug2", "debug3", "debug4"};

static const int NUM_SENSORS = 88;  // stove limit (0x57 + 1)

struct SettableControl {
  const char *name;
  long minApi, maxApi;  // range in API units (whole numbers)
  long scale;           // raw = api * scale
};
// Only these may be changed through the API. Everything else is sent back unchanged.
// The stove stores temperatures as whole degrees (raw / 10), so only whole degrees.
static const SettableControl SETTABLE[] = {
    {"onOff", 0, 1, 1},
    {"operatingMode", 0, 2, 1},
    {"heatingPower", 30, 100, 1},
    {"targetTemperature", 14, 28, 10},
    {"setBackTemperature", 12, 20, 10},
    {"heatingTimesActiveForComfort", 0, 1, 1},
    {"frostProtectionActive", 0, 1, 1},
    {"frostProtectionTemperature", 4, 10, 10},
};

static long ctrlVal[NUM_CONTROLS];
static bool ctrlSeen[NUM_CONTROLS];
static long sensVal[NUM_SENSORS];
static bool sensSeen[NUM_SENSORS];
static long ctrlRev = 0;  // mirrors the stove's revision entry (table position 0)

// queued set request (raw values), applied at the next safe point of the poll cycle
static bool setPending = false;
static uint32_t setQueuedMs = 0;
static long setRaw[NUM_CONTROLS];
static bool setMask[NUM_CONTROLS];
// the request that was sent and is being verified
static bool verifyPending = false;
static uint32_t verifyStartMs = 0;
static long verifySent[NUM_CONTROLS];
static bool verifyMask[NUM_CONTROLS];
static bool verifySeen[NUM_CONTROLS];
static String lastSetResult = "-";

// ---------------------------------------------------------------------------
// Logging (ring buffer, visible at /api/log). Never log the WLAN key.
// ---------------------------------------------------------------------------
static const int LOG_LINES = 80;
static String logBuf[LOG_LINES];
static int logHead = 0;

static void (*logHook)(const String &) = nullptr;  // set by the MQTT client

static void logLine(const String &s) {
  String line = String(millis() / 1000) + "s " + s;
  logBuf[logHead] = line;
  logHead = (logHead + 1) % LOG_LINES;
  if (logHook) logHook(line);
#if defined(LOG_SERIAL)
  LOG_SERIAL.println(line);
#endif
}

static String shorten(const String &s, size_t n = 160) {
  String t = s;
  t.replace("\r", "\\r");
  t.replace("\n", "\\n");
  if (t.length() > n) t = t.substring(0, n) + "...";
  return t;
}

static String printable(const String &s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    o += (c >= 0x20 && c < 0x7f) ? c : '?';
  }
  return o;
}

// ---------------------------------------------------------------------------
// Link layer
// ---------------------------------------------------------------------------
static const size_t RX_MAX = 4096;
static const size_t TX_MAX = 1900;  // stove RX buffer is 2048 bytes
static char rxBuf[RX_MAX + 1];
static size_t rxLen = 0;
static uint32_t lastRxMs = 0;
static volatile bool rxCorrupt = false;
static uint32_t txQuietUntil = 0;
static uint32_t lastStoveMsgMs = 0;

// The stove only sends when a value changed; the status request every STATUS_INTERVAL_MS
// (30 s) is always answered. Without any message for longer than that plus a margin the
// values are stale: report "not ready", refuse set commands and hold back applies.
#ifndef STOVE_FRESH_MS
#define STOVE_FRESH_MS (STATUS_INTERVAL_MS + 15000)
#endif
static bool stoveFresh() { return millis() - lastStoveMsgMs < STOVE_FRESH_MS; }
static const uint32_t RX_IDLE_MS = 100;       // end of a stove message
static const uint32_t RX_IDLE_LONG_MS = 600;  // POST_* not ending in ';' yet -> wait longer

static bool timeReached(uint32_t t) { return (int32_t)(millis() - t) >= 0; }

static bool linkUp() {
#if defined(BRIDGE_USB_DEVICE)
  return tud_mounted();
#else
  return true;
#endif
}

#if defined(BRIDGE_USB_DEVICE)
// The stove never sets DTR. TinyUSB then keeps its TX FIFO "overwritable", so we must never
// write more than the free space, otherwise unsent data is overwritten.
static bool usbWrite(const uint8_t *p, size_t len) {
  uint32_t t0 = millis();
  uint32_t timeout = 1000 + len * 4;
  while (len) {
    if (!tud_mounted()) return false;
    uint32_t room = tud_cdc_n_write_available(0);
    if (room) {
      uint32_t n = tud_cdc_n_write(0, p, len < room ? len : room);
      p += n;
      len -= n;
    }
    tud_cdc_n_write_flush(0);
    if (len) {
      if (millis() - t0 > timeout) return false;
      delay(1);
    }
  }
  return true;
}

static void onUsbEvent(void *, esp_event_base_t, int32_t id, void *) {
  if (id == ARDUINO_USB_CDC_RX_OVERFLOW_EVENT) rxCorrupt = true;
}
#endif

static uint32_t gapFor(size_t len) {
  return GAP_BASE_MS + (uint32_t)(((uint64_t)len * GAP_PER_BYTE_US) / 1000);
}

static bool linkSend(const String &msg) {
  if (msg.length() > TX_MAX) {
    logLine("TX verweigert, zu lang: " + String(msg.length()));
    return false;
  }
  bool ok = true;
#if defined(BRIDGE_USB_DEVICE)
  ok = usbWrite((const uint8_t *)msg.c_str(), msg.length());
#else
  Serial.write((const uint8_t *)msg.c_str(), msg.length());
  Serial.flush();
#endif
  txQuietUntil = millis() + gapFor(msg.length());
  logLine("-> " + shorten(msg));
  if (!ok) logLine("TX unvollstaendig (USB blockiert oder getrennt)");
  return ok;
}

// ---------------------------------------------------------------------------
// Protocol state
// ---------------------------------------------------------------------------
enum State { ST_WAIT_LINK, ST_HELLO, ST_STATUS, ST_REGISTER, ST_RUN };
static State state = ST_WAIT_LINK;
static const char *stateName(State s) {
  switch (s) {
    case ST_WAIT_LINK: return "wait_link";
    case ST_HELLO: return "hello";
    case ST_STATUS: return "status";
    case ST_REGISTER: return "register";
    case ST_RUN: return "run";
  }
  return "?";
}
static uint32_t nextActionMs = 0;
static int attempts = 0;
static bool versionOk = false;
static bool statusOk = false;
static int cycleStep = 0;
static uint32_t lastStatusReqMs = 0;
static uint32_t lastCtrlRegMs = 0;
static uint32_t lastSensRegMs = 0;
static bool postAfterCdc = false;
static bool postFollowsCdc = false;
static bool scanRequested = false;
static int scanState = 0;  // 0 idle, 1 running
static uint32_t scanStartMs = 0;
static int scanTries = 0;
static uint32_t lastNetworksMs = 0;

// data from the stove's status answer
static String stoveSsid, stovePass;
static int stoveWifiOnOff = -1;
static String stoveStatusInts;

static void setState(State s) {
  state = s;
  nextActionMs = millis();
  attempts = 0;
  logLine(String("Zustand -> ") + stateName(s));
}

static void resetTables() {
  for (int i = 0; i < NUM_CONTROLS; i++) ctrlSeen[i] = false;
  for (int i = 0; i < NUM_SENSORS; i++) sensSeen[i] = false;
}

static void dropSet(const char *reason) {
  if (setPending || verifyPending) {
    lastSetResult = reason;
    logLine(String("Schaltbefehl ") + reason);
  }
  setPending = verifyPending = false;
}

static void resetSession() {
  versionOk = statusOk = false;
  postAfterCdc = postFollowsCdc = false;
  scanRequested = false;
  resetTables();
  rxLen = 0;
  dropSet("verworfen (Verbindung neu aufgebaut)");
}

// ---------------------------------------------------------------------------
// WLAN
// ---------------------------------------------------------------------------
static String wifiSsid, wifiPass;
static uint32_t wifiLastBegin = 0;
static uint32_t wifiBackoff = 30000;
static bool mdnsStarted = false;

static void wifiBegin() {
  logLine("WLAN: verbinde mit '" + printable(wifiSsid) + "'");
  WiFi.disconnect();
  delay(20);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
#if defined(BRIDGE_USB_DEVICE)
  // the S3 draws a current spike while the radio starts; on weak USB supplies this
  // triggers the brownout reset. Lower transmit power avoids that.
  WiFi.setTxPower(WIFI_TX_POWER_START);
#endif
  wifiLastBegin = millis();
}

static void wifiApply(const String &ssid, const String &pass) {
  if (ssid.length() == 0) return;
  if (ssid == wifiSsid && pass == wifiPass) return;  // unchanged
  wifiSsid = ssid;
  wifiPass = pass;
  wifiBackoff = 30000;
  wifiBegin();
}

static void wifiLoop() {
  static wl_status_t last = WL_IDLE_STATUS;
  wl_status_t st = WiFi.status();
  if (st != last) {
    last = st;
    if (st == WL_CONNECTED) {
      wifiBackoff = 30000;
      logLine("WLAN verbunden, IP " + WiFi.localIP().toString() + " RSSI " + String(WiFi.RSSI()));
      if (!mdnsStarted && MDNS.begin(BRIDGE_HOSTNAME)) {
#if HTTP_API_ENABLE
        MDNS.addService("http", "tcp", 80);
#endif
        mdnsStarted = true;
      }
    } else {
      logLine("WLAN Status " + String((int)st));
    }
  }
  // the core does not retry after every kind of disconnect -> retry ourselves with backoff
  if (wifiSsid.length() && st != WL_CONNECTED && scanState == 0 &&
      millis() - wifiLastBegin > wifiBackoff) {
    wifiBegin();
    wifiBackoff = wifiBackoff * 2 > 300000 ? 300000 : wifiBackoff * 2;
  }
}

// ---------------------------------------------------------------------------
// Message builders
// ---------------------------------------------------------------------------
static String buildVersion() {
  return String("GET_CDCDEVICE_VERSION=0; bl_version=") + CDC_BL_VERSION +
         "; app_version=" + CDC_APP_VERSION + "; app_revision=" + CDC_APP_REVISION +
         "; cdc_device=" + CDC_DEVICE_TYPE + "; ";
}

// Current mirror; position 0 always carries our revision: the stove stores every value of a
// GET_CONTROLS (also with flag 0), and a lower revision would trigger "new revision detected".
static void controlsSnapshot(long *out) {
  for (int i = 0; i < NUM_CONTROLS; i++) out[i] = ctrlSeen[i] ? ctrlVal[i] : 0;
  out[0] = ctrlRev;
}

// GET_CONTROLS=<flag>; name=value; ... (always all 38 entries: the stove applies by position)
static String buildControls(int flag, const long *vals) {
  String m = String("GET_CONTROLS=") + flag + "; ";
  for (int i = 0; i < NUM_CONTROLS; i++) {
    m += CONTROL_NAMES[i];
    m += "=";
    m += String(vals[i]);
    m += "; ";
  }
  return m;
}

static String sensorName(int i) {
  char b[8];
  snprintf(b, sizeof(b), "s%02d", i);
  return String(b);
}

static String buildSensors() {
  String m = "GET_SENSORS=0; ";
  for (int i = 0; i < NUM_SENSORS; i++) m += sensorName(i) + "=0; ";
  return m;
}

static String buildRevision() {
  long rssi = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : -90;
  if (rssi < -99) rssi = -99;
  if (rssi > -1) rssi = -1;
  return String("GET_REVISION=") + rssi + "; controls=" + ctrlRev + "; sensors=0; ";
}

// printable ASCII only, at most n-1 chars: the stove copies strings without length checks
static String clip(const String &s, size_t n) {
  String t;
  for (size_t i = 0; i < s.length() && t.length() < n - 1; i++) {
    char c = s[i];
    if (c >= 0x20 && c < 0x7f) t += c;
  }
  return t;
}

static String hexEncode(const String &s) {
  static const char *H = "0123456789ABCDEF";
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    o += H[c >> 4];
    o += H[c & 15];
  }
  return o;
}

// Text that must never reach the stove inside a string field: the stove searches the whole
// buffer for command words before it tokenizes (relevant for cdc_device 1 only; type 3 is hex).
static bool unsafeForStove(const String &s) {
  static const char *const BAD[] = {"GET_", "POST_", "TRANSFER_COMPLETED", "914_1", "CDCDEVICE",
                                    "WIFI_VERSION", ";", "="};
  for (const char *b : BAD)
    if (s.indexOf(b) >= 0) return true;
  return false;
}

// SSID as the stove expects it: hex for type 3 (max 31 bytes), plain text for type 1.
static bool ssidForStove(const String &raw, String &out) {
  if (raw.length() == 0 || raw.length() > 31) return false;
  if (CDC_DEVICE_TYPE == 3) {
    out = hexEncode(raw);
    return true;
  }
  out = clip(raw, 63);
  return out.length() >= 2 && !unsafeForStove(out);
}

// GET_CDCDEVICE_STATUS: the stove skips "<cmd>=;\n", "<x>=;\n", "<line>\n" (literal delimiters),
// then reads one field per line into its CDC status struct (field sizes from the stove firmware).
static String buildCdcStatus() {
  bool conn = WiFi.status() == WL_CONNECTED;
  long rssi = conn ? WiFi.RSSI() : -90;
  String ssid;
  if (!ssidForStove(wifiSsid, ssid)) ssid = "";
  String m = "GET_CDCDEVICE_STATUS=;\n=;\n\n";
  m += "0\n";                        // monitoring
  m += String(conn ? 1 : 0) + "\n";  // on_off
  m += "0\n";                        // scan_command
  m += "0\n";                        // init_command
  m += String(conn ? 1 : 0) + "\n";  // initialised
  m += String(conn ? 1 : 0) + "\n";  // symbol
  m += "0\n";                        // error (stick's own WLAN error code)
  m += String(CDC_BL_VERSION) + "\n";
  m += String(CDC_APP_VERSION) + "\n";
  m += String(CDC_APP_REVISION) + "\n";
  m += "0\n";                        // spwf_version
  m += String(rssi) + "\n";          // rssi
  m += "bridge\n";                   // id       (16 bytes)
  m += "\n";                         // token    (16 bytes)
  m += "1\n";                        // protocol (4 bytes)
  m += ssid + "\n";                  // ssid     (63 bytes)
  m += "\n";                         // wpa2     (never sent back)
  m += clip(conn ? WiFi.localIP().toString() : String(""), 16) + "\n";  // ip  (16 bytes)
  m += clip(WiFi.macAddress(), 32) + "\n";                             // mac (32 bytes)
  m += "0\n0\n0\n";                  // update_dialogue, ota_update_revision, ota_update_progress
  return m;
}

static String buildNetworks(int n) {
  String m = "GET_NETWORKS=0\n";
  int sent = 0;
  for (int i = 0; i < n && sent < 16; i++) {
    String s;
    if (!ssidForStove(WiFi.SSID(i), s)) continue;
    long r = WiFi.RSSI(i);
    if (r < -99) r = -99;
    if (r > -1) r = -1;
    m += s + "=" + String(r) + "\n";
    sent++;
  }
  logLine("WLAN-Suche: " + String(sent) + " Netze an den Ofen");
  return m;
}

// ---------------------------------------------------------------------------
// Parsers
// ---------------------------------------------------------------------------
static int controlIndex(const String &name) {
  for (int i = 0; i < NUM_CONTROLS; i++)
    if (name == CONTROL_NAMES[i]) return i;
  return -1;
}

static int sensorIndex(const String &name) {
  if (name.length() != 3 || name[0] != 's' || !isdigit((unsigned char)name[1]) ||
      !isdigit((unsigned char)name[2]))
    return -1;
  int i = name.substring(1).toInt();
  return (i >= 0 && i < NUM_SENSORS) ? i : -1;
}

static bool parseLongStrict(String s, long &out) {
  s.trim();
  if (s.length() == 0) return false;
  char *end = nullptr;
  out = strtol(s.c_str(), &end, 10);
  return end && *end == 0;
}

// "a=1; b=2; " -> callback per complete pair. A trailing piece without ';' is ignored
// (it may be cut off), as is any pair whose value is not a complete integer.
template <typename F>
static int parsePairs(const String &body, F cb) {
  int pos = 0, bad = 0;
  while (true) {
    int semi = body.indexOf(';', pos);
    if (semi < 0) break;
    String pair = body.substring(pos, semi);
    pos = semi + 1;
    pair.trim();
    if (pair.length() == 0) continue;
    int eq = pair.indexOf('=');
    long v;
    if (eq <= 0 || !parseLongStrict(pair.substring(eq + 1), v)) {
      bad++;
      continue;
    }
    cb(pair.substring(0, eq), v);
  }
  return bad;
}

static bool isHex(const String &s) {
  if (s.length() == 0 || (s.length() % 2)) return false;
  for (size_t i = 0; i < s.length(); i++)
    if (!isxdigit((unsigned char)s[i])) return false;
  return true;
}

static String hexDecode(const String &s) {
  String o;
  for (size_t i = 0; i + 1 < s.length(); i += 2) {
    char b[3] = {s[i], s[i + 1], 0};
    o += (char)strtol(b, nullptr, 16);
  }
  return o;
}

static void handleStoveStatus(const String &msg) {
  // split keeping empty lines
  String lines[24];
  int n = 0, pos = 0;
  while (n < 24 && pos <= (int)msg.length()) {
    int nl = msg.indexOf('\n', pos);
    if (nl < 0) nl = msg.length();
    lines[n++] = msg.substring(pos, nl);
    pos = nl + 1;
  }
  // lines[0] = "POST_CDCDEVICE_STATUS=0;", [1..12] ints, [13] id, [14] token, [15] protocol,
  // [16] ssid, [17] wpa2, [18] ip, [19] mac, [20] update_dialogue (type 3)
  bool fromCdc = postFollowsCdc;
  postFollowsCdc = false;
  if (n < 18) {
    logLine("Ofen-Status zu kurz (" + String(n) + " Zeilen)");
    return;
  }
  statusOk = true;
  stoveWifiOnOff = lines[2].toInt();
  // scan_command is only valid in an answer that directly follows our GET_CDCDEVICE_STATUS
  if (SEND_CDC_STATUS && fromCdc && lines[3].toInt() == 1 && scanState == 0 &&
      millis() - lastNetworksMs > 15000) {
    scanRequested = true;
  }
  String ssid = lines[16];
  bool ssidOk = true;
  if (CDC_DEVICE_TYPE == 3) {
    // The stove writes the hex SSID unbounded; a 32-char SSID runs into the key field.
    if (isHex(ssid) && ssid.length() <= 62) ssid = hexDecode(ssid);
    else ssidOk = false;
  }
  stoveSsid = ssidOk ? ssid : String("");
  stovePass = lines[17];
  String summary;
  for (int i = 1; i <= 12 && i < n; i++) summary += lines[i] + (i < 12 ? "," : "");
  stoveStatusInts = summary;
  logLine("Ofen-Status ints=" + summary +
          (ssidOk ? " ssid='" + printable(stoveSsid) + "'"
                  : " ssid ungueltig (Laenge " + String(lines[16].length()) +
                        ", evtl. laenger als 31 Zeichen -> WIFI_SSID_OVERRIDE nutzen)") +
          " key=" + (stovePass.length() ? "(gesetzt)" : "(leer)") +
          (scanRequested ? " Netzsuche angefordert" : ""));
  if (String(WIFI_SSID_OVERRIDE).length() == 0 && ssidOk) wifiApply(stoveSsid, stovePass);
}

static bool controlsComplete() {
  for (int i = 0; i < NUM_CONTROLS; i++)
    if (!ctrlSeen[i]) return false;
  return true;
}

static bool anySensorSeen() {
  for (int i = 0; i < NUM_SENSORS; i++)
    if (sensSeen[i]) return true;
  return false;
}

static void finishVerify() {
  if (!verifyPending) return;
  for (int i = 0; i < NUM_CONTROLS; i++)
    if (!verifySeen[i]) return;
  verifyPending = false;
  String bad, other;
  for (int i = 1; i < NUM_CONTROLS; i++) {
    if (ctrlVal[i] == verifySent[i]) continue;
    if (verifyMask[i])
      bad += String(CONTROL_NAMES[i]) + "=" + ctrlVal[i] + "(soll " + verifySent[i] + ") ";
    else
      other += String(CONTROL_NAMES[i]) + " ";
  }
  lastSetResult = bad.length() ? "nicht uebernommen: " + bad : String("uebernommen");
  if (other.length()) lastSetResult += " | weitere Abweichung (Bedienung am Ofen?): " + other;
  logLine("Pruefung: " + lastSetResult);
}

static void handleMessage(const String &msg) {
  lastStoveMsgMs = millis();
  int p = msg.indexOf("POST_CDCDEVICE_STATUS=0;");
  if (p >= 0) {
    logLine("<- POST_CDCDEVICE_STATUS (Inhalt nicht protokolliert)");
    handleStoveStatus(msg.substring(p));
    return;
  }
  logLine("<- " + shorten(msg));
  if (msg.indexOf("GET_CDCDEVICE_VERSION_UNFINISHED") >= 0) {
    logLine("Ofen kennt die Bridge nicht (Neustart?) -> neue Anmeldung");
    resetSession();
    setState(ST_HELLO);
    return;
  }
  if (msg.indexOf("GET_CDCDEVICE_VERSION_FINISHED") >= 0) {
    versionOk = true;
    return;
  }
  p = msg.indexOf("POST_CONTROLS=0;");
  if (p >= 0) {
    int bad = parsePairs(msg.substring(p + 16), [](const String &k, long v) {
      int i = controlIndex(k);
      if (i < 0) return;
      ctrlVal[i] = v;
      ctrlSeen[i] = true;
      if (verifyPending) verifySeen[i] = true;
      if (i == 0) ctrlRev = v;
    });
    if (bad) logLine("POST_CONTROLS: " + String(bad) + " fehlerhafte Eintraege ignoriert");
    finishVerify();
    return;
  }
  p = msg.indexOf("POST_SENSORS=0;");
  if (p >= 0) {
    int bad = parsePairs(msg.substring(p + 15), [](const String &k, long v) {
      int i = sensorIndex(k);
      if (i < 0) return;
      sensVal[i] = v;
      sensSeen[i] = true;
    });
    if (bad) logLine("POST_SENSORS: " + String(bad) + " fehlerhafte Eintraege ignoriert");
    return;
  }
}

static void linkLoop() {
  while (LINK.available()) {
    int c = LINK.read();
    if (c < 0) break;
    if (rxLen < RX_MAX) rxBuf[rxLen++] = (char)c;
    else rxCorrupt = true;
    lastRxMs = millis();
  }
  if (!rxLen) return;
  uint32_t idle = millis() - lastRxMs;
  if (idle < RX_IDLE_MS) return;
  rxBuf[rxLen] = 0;
  if (idle < RX_IDLE_LONG_MS &&
      (strstr(rxBuf, "POST_CONTROLS=0;") || strstr(rxBuf, "POST_SENSORS=0;"))) {
    size_t e = rxLen;
    while (e && (rxBuf[e - 1] == ' ' || rxBuf[e - 1] == '\r' || rxBuf[e - 1] == '\n')) e--;
    if (e && rxBuf[e - 1] != ';') return;  // not complete yet
  }
  String msg(rxBuf);
  rxLen = 0;
  if (rxCorrupt) {
    rxCorrupt = false;
    lastStoveMsgMs = millis();
    logLine("Empfangspuffer uebergelaufen, Nachricht verworfen: " + shorten(msg, 60));
    return;
  }
  handleMessage(msg);
}

// ---------------------------------------------------------------------------
// WLAN scan for the stove menu (async, only when the stove asks for it)
// ---------------------------------------------------------------------------
static void scanStart() {
  if (!scanRequested || scanState != 0) return;
  scanRequested = false;
  WiFi.scanNetworks(true, false);
  scanState = 1;
  scanStartMs = millis();
  scanTries++;
}

// returns true if a GET_NETWORKS message was sent
static bool scanFinish() {
  if (scanState != 1) return false;
  int n = WiFi.scanComplete();
  if (n >= 0) {
    linkSend(buildNetworks(n));
    WiFi.scanDelete();
    scanState = 0;
    scanTries = 0;
    lastNetworksMs = millis();
    return true;
  }
  if (n == WIFI_SCAN_FAILED || millis() - scanStartMs > 15000) {
    WiFi.scanDelete();
    scanState = 0;
    if (scanTries < 3) scanRequested = true;
    else {
      scanTries = 0;
      logLine("WLAN-Suche fehlgeschlagen");
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// State machine
// ---------------------------------------------------------------------------
static void sendApply(uint32_t now) {
  long vals[NUM_CONTROLS];
  controlsSnapshot(vals);
  for (int i = 1; i < NUM_CONTROLS; i++)
    if (setMask[i]) vals[i] = setRaw[i];
  ctrlRev = ctrlRev + 1;
  vals[0] = ctrlRev;
  for (int i = 0; i < NUM_CONTROLS; i++) {
    verifySent[i] = vals[i];
    verifyMask[i] = setMask[i];
    verifySeen[i] = false;
    setMask[i] = false;
  }
  setPending = false;
  verifyPending = true;
  verifyStartMs = now;
  bool ok = linkSend(buildControls(1, vals));
  lastSetResult = ok ? "gesendet, wird geprueft" : "Senden unvollstaendig - Werte pruefen!";
}

static void sendReadBack(uint32_t now) {
  long vals[NUM_CONTROLS];
  for (int i = 0; i < NUM_CONTROLS; i++) vals[i] = verifySent[i];
  vals[0] = ctrlRev;
  linkSend(buildControls(0, vals));  // flag 0 -> stove re-sends all controls
  lastCtrlRegMs = now;
}

static void maintenance(uint32_t now) {
  if (SEND_CDC_STATUS && postAfterCdc) {
    linkSend("POST_CDCDEVICE_STATUS");
    postAfterCdc = false;
    postFollowsCdc = true;
    return;
  }
  if (scanFinish()) return;
  if (now - lastStatusReqMs > STATUS_INTERVAL_MS) {
    lastStatusReqMs = now;
    if (SEND_CDC_STATUS) {
      linkSend(buildCdcStatus());
      postAfterCdc = true;
    } else {
      linkSend("POST_CDCDEVICE_STATUS");
    }
    return;
  }
  if (!controlsComplete() && now - lastCtrlRegMs > 20000) {
    long vals[NUM_CONTROLS];
    controlsSnapshot(vals);
    linkSend(buildControls(0, vals));
    lastCtrlRegMs = now;
    return;
  }
  if (!anySensorSeen() && now - lastSensRegMs > 20000) {
    linkSend(buildSensors());
    lastSensRegMs = now;
    return;
  }
}

static void protocolLoop() {
  uint32_t now = millis();
  if (!linkUp()) {
    if (state != ST_WAIT_LINK) {
      resetSession();
      setState(ST_WAIT_LINK);
    }
    return;
  }
  if (state == ST_WAIT_LINK) {
    resetSession();
    setState(ST_HELLO);
    nextActionMs = now + 2000;  // give the stove time after enumeration
    return;
  }
  if (verifyPending && now - verifyStartMs > VERIFY_TIMEOUT_MS) {
    verifyPending = false;
    lastSetResult = "ungeprueft (keine vollstaendige Rueckmeldung)";
    logLine("Pruefung: " + lastSetResult);
  }
  if (setPending && now - setQueuedMs > SET_EXPIRE_MS) {
    setPending = false;
    lastSetResult = "verworfen (zu alt)";
    logLine("Schaltbefehl verworfen (zu alt)");
  }
  scanStart();
  if (rxLen || !timeReached(txQuietUntil) || !timeReached(nextActionMs)) return;

  if ((state == ST_RUN || state == ST_REGISTER) && now - lastStoveMsgMs > WATCHDOG_MS) {
    logLine("Keine Antwort vom Ofen seit " + String(WATCHDOG_MS / 1000) + " s -> neue Anmeldung");
    resetSession();
    setState(ST_HELLO);
    return;
  }

  switch (state) {
    case ST_HELLO:
      if (versionOk) {
        setState(ST_STATUS);
        return;
      }
      linkSend(buildVersion());
      nextActionMs = now + 3000;
      break;

    case ST_STATUS:
      if (statusOk || attempts >= 3) {
        if (!statusOk) logLine("Kein Ofen-Status, weiter ohne WLAN-Daten");
        setState(ST_REGISTER);
        return;
      }
      attempts++;
      linkSend("POST_CDCDEVICE_STATUS");
      lastStatusReqMs = now;
      nextActionMs = now + 2500;
      break;

    case ST_REGISTER:
      if (attempts == 0) {
        long vals[NUM_CONTROLS];
        controlsSnapshot(vals);
        linkSend(buildControls(0, vals));
        lastCtrlRegMs = now;
        attempts = 1;
      } else {
        linkSend(buildSensors());
        lastSensRegMs = now;
        setState(ST_RUN);
        lastStoveMsgMs = now;
        cycleStep = 0;
      }
      break;

    case ST_RUN:
      switch (cycleStep) {
        case 0:
          linkSend(buildRevision());
          cycleStep = 1;
          break;
        case 1:  // first TRANSFER_COMPLETED: controls if flagged, else sensors
        case 2:  // second: sensors if both were flagged
          linkSend("TRANSFER_COMPLETED");
          cycleStep++;
          break;
        case 3:
          // both transfer flags are clear now -> the stove accepts an apply
          if (setPending && !verifyPending && controlsComplete() && stoveFresh()) {
            sendApply(now);
            cycleStep = 4;
          } else {
            cycleStep = 5;
          }
          break;
        case 4:
          sendReadBack(now);
          cycleStep = 5;
          break;
        case 5:
        default:
          maintenance(now);
          nextActionMs = now + POLL_INTERVAL_MS;
          cycleStep = 0;
          break;
      }
      break;

    default:
      break;
  }
}

// ---------------------------------------------------------------------------
// HTTP API
// ---------------------------------------------------------------------------
static WebServer server(80);

static bool authOk() {
  if (sizeof(API_KEY) <= 1) return true;
  if (server.arg("key") == API_KEY) return true;
  server.send(403, "text/plain", "bad key");
  return false;
}

static String jsonEsc(const String &s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') {
      o += '\\';
      o += c;
    } else if (c >= 0x20 && c < 0x7f) {
      o += c;
    }
  }
  return o;
}

// Numeric code of lastSetResult for Loxone (which can only parse numbers):
// 0 nichts, 1 laeuft, 2 uebernommen, 3 nicht uebernommen, 4 ungeprueft, 5 verworfen/Fehler
static int setResultCode() {
  const String &r = lastSetResult;
  if (r.startsWith("eingereiht") || r.startsWith("gesendet")) return 1;
  if (r.startsWith("uebernommen")) return 2;
  if (r.startsWith("nicht uebernommen")) return 3;
  if (r.startsWith("ungeprueft")) return 4;
  if (r.startsWith("verworfen") || r.startsWith("Senden unvollstaendig")) return 5;
  return 0;
}

static String statusJson() {
  String j = "{";
  // numeric fields first, for Loxone virtual HTTP inputs
  j += "\"ready\":" + String((state == ST_RUN && controlsComplete() && stoveFresh()) ? 1 : 0) + ",";
  j += "\"linkOk\":" + String(linkUp() ? 1 : 0) + ",";
  j += "\"setBusy\":" + String((setPending || verifyPending) ? 1 : 0) + ",";
  j += "\"setResultCode\":" + String(setResultCode()) + ",";
  j += "\"state\":\"" + String(stateName(state)) + "\",";
  j += "\"link\":" + String(linkUp() ? "true" : "false") + ",";
  j += "\"versionOk\":" + String(versionOk ? "true" : "false") + ",";
  j += "\"controlsComplete\":" + String(controlsComplete() ? "true" : "false") + ",";
  j += "\"lastStoveMsgAgoS\":" + String((millis() - lastStoveMsgMs) / 1000) + ",";
  j += "\"setPending\":" + String((setPending || verifyPending) ? "true" : "false") + ",";
  j += "\"lastSetResult\":\"" + jsonEsc(lastSetResult) + "\",";
  j += "\"revision\":" + String(ctrlRev) + ",";
  j += "\"stoveWifiOnOff\":" + String(stoveWifiOnOff) + ",";
  j += "\"stoveStatus\":\"" + jsonEsc(stoveStatusInts) + "\",";
  j += "\"stoveSsid\":\"" + jsonEsc(stoveSsid) + "\",";
  j += "\"wifi\":{\"ssid\":\"" + jsonEsc(WiFi.SSID()) + "\",\"rssi\":" + String(WiFi.RSSI()) +
       ",\"ip\":\"" + WiFi.localIP().toString() + "\"},";
  j += "\"controls\":{";
  bool first = true;
  for (int i = 0; i < NUM_CONTROLS; i++) {
    if (!ctrlSeen[i]) continue;
    if (!first) j += ",";
    first = false;
    j += "\"" + String(CONTROL_NAMES[i]) + "\":" + String(ctrlVal[i]);
  }
  j += "},\"sensors\":{";
  first = true;
  for (int i = 0; i < NUM_SENSORS; i++) {
    if (!sensSeen[i]) continue;
    if (!first) j += ",";
    first = false;
    j += "\"" + sensorName(i) + "\":" + String(sensVal[i]);
  }
  j += "}}";
  return j;
}

static void apiStatus() {
  if (!authOk()) return;
  server.send(200, "application/json", statusJson());
}

// /api/get?name=onOff  -> plain number (raw value), for Loxone virtual HTTP inputs
static void apiGet() {
  if (!authOk()) return;
  String n = server.arg("name");
  int i = controlIndex(n);
  if (i >= 0 && ctrlSeen[i]) {
    server.send(200, "text/plain", String(ctrlVal[i]));
    return;
  }
  i = sensorIndex(n);
  if (i >= 0 && sensSeen[i]) {
    server.send(200, "text/plain", String(sensVal[i]));
    return;
  }
  server.send(404, "text/plain", "unknown or not yet received");
}

// /api/set?onOff=1&targetTemperature=22   (temperatures in whole degC)
// A new request starts with an empty mask; while one is still queued, values are merged.
static void beginSet() {
  if (!setPending)
    for (int k = 0; k < NUM_CONTROLS; k++) setMask[k] = false;
}

static void queueSet(int i, long raw) {
  setRaw[i] = raw;
  setMask[i] = true;
}

static void apiSet() {
  if (!authOk()) return;
  if (state != ST_RUN || !controlsComplete()) {
    server.send(503, "text/plain", "stove values not complete yet");
    return;
  }
  if (!stoveFresh()) {
    server.send(503, "text/plain", "no recent answer from stove");
    return;
  }
  String err;
  int idx[NUM_CONTROLS];
  long raw[NUM_CONTROLS];
  int cnt = 0;
  for (int k = 0; k < server.args() && cnt < NUM_CONTROLS; k++) {
    String a = server.argName(k);
    if (a == "key") continue;
    const SettableControl *sc = nullptr;
    for (const auto &s : SETTABLE)
      if (a == s.name) sc = &s;
    if (!sc) {
      err += a + " not settable; ";
      continue;
    }
    String v = server.arg(k);
    v.trim();
    v.replace(",", ".");
    char *end = nullptr;
    double d = strtod(v.c_str(), &end);
    long iv = lround(d);
    if (v.length() == 0 || !end || *end != 0 || fabs(d - (double)iv) > 0.001) {
      err += a + " needs a whole number; ";
      continue;
    }
    if (iv < sc->minApi || iv > sc->maxApi) {
      err += a + " out of range " + String(sc->minApi) + ".." + String(sc->maxApi) + "; ";
      continue;
    }
    idx[cnt] = controlIndex(sc->name);
    raw[cnt] = iv * sc->scale;
    cnt++;
  }
  if (err.length() || cnt == 0) {
    server.send(400, "text/plain", err.length() ? err : "nothing to set");
    return;
  }
  beginSet();
  for (int k = 0; k < cnt; k++) queueSet(idx[k], raw[k]);
  setPending = true;
  setQueuedMs = millis();
  lastSetResult = "eingereiht";
  logLine("Schaltbefehl per HTTP eingereiht");
  server.send(200, "application/json", "{\"queued\":true}");
}

static void apiLog() {
  if (!authOk()) return;
  String o;
  for (int k = 0; k < LOG_LINES; k++) {
    const String &l = logBuf[(logHead + k) % LOG_LINES];
    if (l.length()) o += l + "\n";
  }
  server.send(200, "text/plain", o);
}

static void pageRoot() {
  String h = "<!DOCTYPE html><html><head><meta charset='utf-8'><title>RIKA Bridge</title>"
             "<meta name='viewport' content='width=device-width'></head><body style='font-family:sans-serif'>"
             "<h1>RIKA Bridge</h1><pre id='s'>...</pre><p><a id='l' href='/api/log'>Log</a></p>"
             "<script>const q=location.search;document.getElementById('l').href='/api/log'+q;"
             "async function u(){const r=await fetch('/api/status'+q);"
             "document.getElementById('s').textContent=r.ok?JSON.stringify(await r.json(),null,1):"
             "'Fehler '+r.status+' (Schluessel per ?key=... angeben)'}u();setInterval(u,3000)</script>"
             "</body></html>";
  server.send(200, "text/html", h);
}

// ---------------------------------------------------------------------------
// Modbus TCP server (optional, for one combined Loxone Modbus template)
// Modbus has no authentication: connections are accepted from MODBUS_ALLOWED_IP only.
//
// Input registers (FC4)        Discrete inputs (FC2)     Holding registers (FC3/6/16)   Coils (FC1/5)
//  0 ready                      0 ready                   0 heatingPower %               0 stove ON  (write 1 = pulse)
//  1 linkOk                     1 linkOk                  1 targetTemperature degC       1 stove OFF (write 1 = pulse)
//  2 setBusy                    2 setBusy                 2 setBackTemperature degC      2 heatingTimesActiveForComfort
//  3 setResultCode              3 onOff                   3 operatingMode                3 frostProtectionActive
//  4 lastStoveMsgAgoS           4 heatingTimesActive      4 frostProtectionTemp. degC
//  5 onOff                      5 frostProtectionActive
//  6 operatingMode
//  7 heatingPower %
//  8 targetTemperature   (tenths of degC)
//  9 setBackTemperature  (tenths of degC)
// 10 heatingTimesActiveForComfort
// 11 frostProtectionActive
// 12 frostProtectionTemperature (tenths of degC)
// 13 room temperature s00 (tenths of degC, 1024 = no sensor)
// ---------------------------------------------------------------------------
#ifndef MODBUS_ENABLE
#define MODBUS_ENABLE 0
#endif
#ifndef MODBUS_PORT
#define MODBUS_PORT 502
#endif
#ifndef MODBUS_ALLOWED_IP
#define MODBUS_ALLOWED_IP ""
#endif

#if MODBUS_ENABLE
#if !defined(BRIDGE_ALLOW_NO_KEY)
static_assert(sizeof(MODBUS_ALLOWED_IP) > 1,
              "Set MODBUS_ALLOWED_IP (IP of your Miniserver) in include/config.h or build with -DBRIDGE_ALLOW_NO_KEY");
#endif

static WiFiServer mbServer(MODBUS_PORT);
static WiFiClient mbClient;
static uint8_t mbBuf[300];
static size_t mbLen = 0;
static uint32_t mbLastMs = 0;

static const int MB_NUM_INPUT = 14, MB_NUM_DISCRETE = 6, MB_NUM_HOLDING = 5, MB_NUM_COILS = 4;
static const char *const MB_HOLDING[MB_NUM_HOLDING] = {
    "heatingPower", "targetTemperature", "setBackTemperature", "operatingMode", "frostProtectionTemperature"};

static bool mbReady() { return state == ST_RUN && controlsComplete() && stoveFresh(); }
static uint16_t mbU16(long v) { return v < 0 ? 0 : (v > 65535 ? 65535 : (uint16_t)v); }
static long mbCtrl(const char *name) {
  int i = controlIndex(name);
  return (i >= 0 && ctrlSeen[i]) ? ctrlVal[i] : 0;
}
static const SettableControl *mbSettable(const char *name) {
  for (const auto &s : SETTABLE)
    if (strcmp(s.name, name) == 0) return &s;
  return nullptr;
}

static uint16_t mbInputReg(int a) {
  switch (a) {
    case 0: return mbReady() ? 1 : 0;
    case 1: return linkUp() ? 1 : 0;
    case 2: return (setPending || verifyPending) ? 1 : 0;
    case 3: return (uint16_t)setResultCode();
    case 4: return mbU16((long)((millis() - lastStoveMsgMs) / 1000));
    case 5: return mbU16(mbCtrl("onOff"));
    case 6: return mbU16(mbCtrl("operatingMode"));
    case 7: return mbU16(mbCtrl("heatingPower"));
    case 8: return mbU16(mbCtrl("targetTemperature"));
    case 9: return mbU16(mbCtrl("setBackTemperature"));
    case 10: return mbU16(mbCtrl("heatingTimesActiveForComfort"));
    case 11: return mbU16(mbCtrl("frostProtectionActive"));
    case 12: return mbU16(mbCtrl("frostProtectionTemperature"));
    case 13: return sensSeen[0] ? mbU16(sensVal[0]) : 1024;
  }
  return 0;
}
static bool mbDiscrete(int a) {
  switch (a) {
    case 0: return mbReady();
    case 1: return linkUp();
    case 2: return setPending || verifyPending;
    case 3: return mbCtrl("onOff") != 0;
    case 4: return mbCtrl("heatingTimesActiveForComfort") != 0;
    case 5: return mbCtrl("frostProtectionActive") != 0;
  }
  return false;
}
static uint16_t mbHoldingReg(int a) {
  const SettableControl *sc = mbSettable(MB_HOLDING[a]);
  return mbU16(mbCtrl(MB_HOLDING[a]) / (sc ? sc->scale : 1));
}
static bool mbCoil(int a) {
  if (a == 2) return mbCtrl("heatingTimesActiveForComfort") != 0;
  if (a == 3) return mbCtrl("frostProtectionActive") != 0;
  return false;  // 0 and 1 are pulses
}

// returns 0 or a Modbus exception code
static uint8_t mbCheck(const char *name, long v) {
  const SettableControl *sc = mbSettable(name);
  if (!sc) return 2;
  if (v < sc->minApi || v > sc->maxApi) return 3;
  return 0;
}
static void mbQueue(const char *name, long v, bool &started) {
  const SettableControl *sc = mbSettable(name);
  if (!started) {
    beginSet();
    started = true;
  }
  queueSet(controlIndex(name), v * sc->scale);
  setPending = true;
  setQueuedMs = millis();
  lastSetResult = "eingereiht";
}

static void mbSend(const uint8_t *req, const uint8_t *pdu, size_t pduLen) {
  uint8_t out[270];
  out[0] = req[0];
  out[1] = req[1];
  out[2] = 0;
  out[3] = 0;
  out[4] = (uint8_t)((pduLen + 1) >> 8);
  out[5] = (uint8_t)((pduLen + 1) & 0xff);
  out[6] = req[6];
  memcpy(out + 7, pdu, pduLen);
  mbClient.write(out, 7 + pduLen);
}
static void mbException(const uint8_t *req, uint8_t code) {
  uint8_t pdu[2] = {(uint8_t)(req[7] | 0x80), code};
  mbSend(req, pdu, 2);
}

static void mbHandle(const uint8_t *req, size_t pduLen) {
  const uint8_t *p = req + 7;
  uint8_t fc = p[0];
  uint8_t pdu[260];
  if (!(fc >= 1 && fc <= 6) && fc != 16) return mbException(req, 1);  // illegal function
  if (pduLen < 5) return mbException(req, 3);
  int addr = (p[1] << 8) | p[2];
  int val = (p[3] << 8) | p[4];

  if (fc == 1 || fc == 2) {
    int n = fc == 1 ? MB_NUM_COILS : MB_NUM_DISCRETE;
    if (val < 1 || val > 2000) return mbException(req, 3);
    if (addr + val > n) return mbException(req, 2);
    int bytes = (val + 7) / 8;
    pdu[0] = fc;
    pdu[1] = (uint8_t)bytes;
    memset(pdu + 2, 0, bytes);
    for (int k = 0; k < val; k++)
      if (fc == 1 ? mbCoil(addr + k) : mbDiscrete(addr + k)) pdu[2 + k / 8] |= (uint8_t)(1 << (k % 8));
    return mbSend(req, pdu, 2 + bytes);
  }
  if (fc == 3 || fc == 4) {
    int n = fc == 3 ? MB_NUM_HOLDING : MB_NUM_INPUT;
    if (val < 1 || val > 125) return mbException(req, 3);
    if (addr + val > n) return mbException(req, 2);
    pdu[0] = fc;
    pdu[1] = (uint8_t)(val * 2);
    for (int k = 0; k < val; k++) {
      uint16_t r = fc == 3 ? mbHoldingReg(addr + k) : mbInputReg(addr + k);
      pdu[2 + 2 * k] = (uint8_t)(r >> 8);
      pdu[3 + 2 * k] = (uint8_t)(r & 0xff);
    }
    return mbSend(req, pdu, 2 + val * 2);
  }
  if (fc == 5) {  // write single coil
    if (addr >= MB_NUM_COILS) return mbException(req, 2);
    if (val != 0xFF00 && val != 0x0000) return mbException(req, 3);
    bool on = val == 0xFF00;
    bool act = on || addr >= 2;  // pulses: writing 0 does nothing
    if (act) {
      if (!mbReady()) return mbException(req, 6);
      bool started = false;
      if (addr == 0) mbQueue("onOff", 1, started);
      else if (addr == 1) mbQueue("onOff", 0, started);
      else if (addr == 2) mbQueue("heatingTimesActiveForComfort", on ? 1 : 0, started);
      else mbQueue("frostProtectionActive", on ? 1 : 0, started);
      logLine("Schaltbefehl per Modbus eingereiht (Coil " + String(addr) + ")");
    }
    return mbSend(req, p, 5);  // echo
  }
  if (fc == 6) {  // write single register
    if (addr >= MB_NUM_HOLDING) return mbException(req, 2);
    uint8_t e = mbCheck(MB_HOLDING[addr], val);
    if (e) return mbException(req, e);
    if (!mbReady()) return mbException(req, 6);
    bool started = false;
    mbQueue(MB_HOLDING[addr], val, started);
    logLine("Schaltbefehl per Modbus eingereiht (Register " + String(addr) + ")");
    return mbSend(req, p, 5);  // echo
  }
  if (fc == 16) {  // write multiple registers
    if (pduLen < 6) return mbException(req, 3);
    int bytes = p[5];
    if (val < 1 || val > 100 || bytes != val * 2 || pduLen < (size_t)(6 + bytes)) return mbException(req, 3);
    if (addr + val > MB_NUM_HOLDING) return mbException(req, 2);
    for (int k = 0; k < val; k++) {
      uint8_t e = mbCheck(MB_HOLDING[addr + k], (p[6 + 2 * k] << 8) | p[7 + 2 * k]);
      if (e) return mbException(req, e);
    }
    if (!mbReady()) return mbException(req, 6);
    bool started = false;
    for (int k = 0; k < val; k++) mbQueue(MB_HOLDING[addr + k], (p[6 + 2 * k] << 8) | p[7 + 2 * k], started);
    logLine("Schaltbefehl per Modbus eingereiht (" + String(val) + " Register)");
    return mbSend(req, p, 5);
  }
  mbException(req, 1);  // illegal function
}

static void modbusLoop() {
  if (mbServer.hasClient()) {
    WiFiClient c = mbServer.accept();
    // MODBUS_ALLOWED_IP may hold several addresses separated by commas
    bool allowed = sizeof(MODBUS_ALLOWED_IP) <= 1 ||
                   ("," + String(MODBUS_ALLOWED_IP) + ",").indexOf("," + c.remoteIP().toString() + ",") >= 0;
    if (!allowed) {
      logLine("Modbus: Verbindung von " + c.remoteIP().toString() + " abgelehnt");
      c.stop();
    } else {
      if (mbClient) mbClient.stop();
      mbClient = c;
      mbClient.setNoDelay(true);
      mbLen = 0;
      mbLastMs = millis();
    }
  }
  if (!mbClient) return;
  if (!mbClient.connected() || millis() - mbLastMs > 120000) {
    mbClient.stop();
    mbLen = 0;
    return;
  }
  while (mbClient.available() && mbLen < sizeof(mbBuf)) {
    mbBuf[mbLen++] = (uint8_t)mbClient.read();
    mbLastMs = millis();
  }
  while (mbLen >= 7) {
    size_t len = ((size_t)mbBuf[4] << 8) | mbBuf[5];  // unit id + PDU
    if (mbBuf[2] || mbBuf[3] || len < 2 || len > 254) {  // not Modbus TCP
      mbClient.stop();
      mbLen = 0;
      return;
    }
    if (mbLen < 6 + len) break;
    mbHandle(mbBuf, len - 1);
    memmove(mbBuf, mbBuf + 6 + len, mbLen - 6 - len);
    mbLen -= 6 + len;
  }
}
#endif  // MODBUS_ENABLE

// ---------------------------------------------------------------------------
// MQTT client (optional, MQTT 3.1.1, QoS 0). The bridge connects out to the broker,
// so no port is opened on the bridge.
//   <prefix>/available      "online" / "offline" (retained, last will)
//   <prefix>/status         status JSON (retained), every 10 s
//   <prefix>/log            log lines
//   <prefix>/set/<name>     command, payload = whole number (same names/ranges as the HTTP API)
//   <prefix>/set_error      reason when a command was rejected
// ---------------------------------------------------------------------------
#if MQTT_ENABLE
static_assert(sizeof(MQTT_HOST) > 1, "Set MQTT_HOST in include/config.h or set MQTT_ENABLE 0");

static WiFiClient mq;
static bool mqUp = false;        // CONNACK received
static bool mqInLog = false;
static uint32_t mqLastTryMs = 0, mqLastRxMs = 0, mqLastPingMs = 0, mqLastStatusMs = 0;
static uint8_t mqBuf[256];
static size_t mqLen = 0;
static size_t mqSkip = 0;        // bytes of an oversized packet still to drop

static void mqPutStr(uint8_t *b, size_t &n, const char *s) {
  size_t l = strlen(s);
  b[n++] = (uint8_t)(l >> 8);
  b[n++] = (uint8_t)(l & 0xff);
  memcpy(b + n, s, l);
  n += l;
}
static bool mqSendPacket(uint8_t type, const uint8_t *head, size_t headLen, const uint8_t *body, size_t bodyLen) {
  uint8_t fh[5];
  size_t n = 0, rem = headLen + bodyLen;
  fh[n++] = type;
  do {
    uint8_t d = rem % 128;
    rem /= 128;
    if (rem) d |= 0x80;
    fh[n++] = d;
  } while (rem);
  if (mq.write(fh, n) != n) return false;
  if (headLen && mq.write(head, headLen) != headLen) return false;
  if (bodyLen && mq.write(body, bodyLen) != bodyLen) return false;
  return true;
}
static bool mqPublish(const String &topic, const String &payload, bool retain) {
  if (!mqUp || topic.length() > 120) return false;
  uint8_t head[130];
  size_t n = 0;
  mqPutStr(head, n, topic.c_str());
  if (!mqSendPacket(retain ? 0x31 : 0x30, head, n, (const uint8_t *)payload.c_str(), payload.length())) {
    mq.stop();
    mqUp = false;
    return false;
  }
  return true;
}
static void mqLog(const String &line) {
  if (mqInLog) return;
  mqInLog = true;
  mqPublish(String(MQTT_PREFIX) + "/log", line, false);
  mqInLog = false;
}

static void mqCommand(const String &name, String v) {
  String err;
  const SettableControl *sc = nullptr;
  for (const auto &s : SETTABLE)
    if (name == s.name) sc = &s;
  v.trim();
  v.replace(",", ".");
  char *end = nullptr;
  double d = strtod(v.c_str(), &end);
  long iv = lround(d);
  if (!sc) err = name + " not settable";
  else if (v.length() == 0 || !end || *end != 0 || fabs(d - (double)iv) > 0.001) err = name + " needs a whole number";
  else if (iv < sc->minApi || iv > sc->maxApi)
    err = name + " out of range " + String(sc->minApi) + ".." + String(sc->maxApi);
  else if (state != ST_RUN || !controlsComplete() || !stoveFresh()) err = "bridge not ready";
  if (err.length()) {
    mqPublish(String(MQTT_PREFIX) + "/set_error", err, false);
    return;
  }
  beginSet();
  queueSet(controlIndex(sc->name), iv * sc->scale);
  setPending = true;
  setQueuedMs = millis();
  lastSetResult = "eingereiht";
  logLine("Schaltbefehl per MQTT eingereiht (" + name + ")");
}

static void mqHandle(uint8_t type, const uint8_t *p, size_t len) {
  if ((type & 0xf0) == 0x20) {  // CONNACK
    if (len >= 2 && p[1] == 0) {
      mqUp = true;
      mqPublish(String(MQTT_PREFIX) + "/available", "online", true);
      uint8_t sub[140];
      size_t n = 0;
      sub[n++] = 0;
      sub[n++] = 1;  // packet id
      mqPutStr(sub, n, MQTT_PREFIX "/set/#");
      sub[n++] = 0;  // QoS 0
      mqSendPacket(0x82, sub, n, nullptr, 0);
      mqLastStatusMs = 0;
      logLine("MQTT verbunden");
    } else {
      logLine("MQTT: Anmeldung abgelehnt (Code " + String(len >= 2 ? p[1] : -1) + ")");
      mq.stop();
    }
    return;
  }
  if ((type & 0xf0) == 0x30) {  // PUBLISH (QoS 0)
    if (len < 2) return;
    size_t tl = ((size_t)p[0] << 8) | p[1];
    if (2 + tl > len) return;
    String topic, payload;
    for (size_t k = 0; k < tl; k++) topic += (char)p[2 + k];
    for (size_t k = 2 + tl; k < len && payload.length() < 24; k++) payload += (char)p[k];
    String pre = String(MQTT_PREFIX) + "/set/";
    if (topic.startsWith(pre)) mqCommand(topic.substring(pre.length()), payload);
  }
}

static void mqttLoop() {
  uint32_t now = millis();
  if (WiFi.status() != WL_CONNECTED) {
    if (mq.connected()) mq.stop();
    mqUp = false;
    return;
  }
  if (!mq.connected()) {
    if (mqUp) logLine("MQTT getrennt");
    mqUp = false;
    if (now - mqLastTryMs < 15000 && mqLastTryMs) return;
    mqLastTryMs = now ? now : 1;
    mqLen = 0;
    mqSkip = 0;
    if (!mq.connect(MQTT_HOST, MQTT_PORT, 1000)) return;
    mq.setNoDelay(true);
    uint8_t b[400];
    size_t n = 0;
    mqPutStr(b, n, "MQTT");
    b[n++] = 4;  // protocol level 3.1.1
    bool auth = sizeof(MQTT_USER) > 1;
    b[n++] = (uint8_t)(0x02 | 0x04 | 0x20 | (auth ? 0xC0 : 0));  // clean session, will, will retain
    b[n++] = 0;
    b[n++] = 60;  // keep alive s
    mqPutStr(b, n, BRIDGE_HOSTNAME);
    mqPutStr(b, n, MQTT_PREFIX "/available");
    mqPutStr(b, n, "offline");
    if (auth) {
      mqPutStr(b, n, MQTT_USER);
      mqPutStr(b, n, MQTT_PASS);
    }
    mqSendPacket(0x10, b, n, nullptr, 0);
    mqLastRxMs = mqLastPingMs = now;
    return;
  }
  // receive
  while (mq.available()) {
    int c = mq.read();
    if (c < 0) break;
    mqLastRxMs = now;
    if (mqSkip) {
      mqSkip--;
      continue;
    }
    if (mqLen < sizeof(mqBuf)) mqBuf[mqLen++] = (uint8_t)c;
    // complete fixed header?
    size_t rem = 0, mult = 1, i = 1;
    bool have = false;
    for (; i < mqLen && i <= 4; i++) {
      rem += (size_t)(mqBuf[i] & 0x7f) * mult;
      mult *= 128;
      if (!(mqBuf[i] & 0x80)) {
        have = true;
        i++;
        break;
      }
    }
    if (!have) continue;
    if (i + rem > sizeof(mqBuf)) {  // too large for us: drop it
      mqSkip = i + rem - mqLen;
      mqLen = 0;
      continue;
    }
    if (mqLen < i + rem) continue;
    mqHandle(mqBuf[0], mqBuf + i, rem);
    mqLen = 0;
  }
  if (now - mqLastRxMs > 90000) {  // broker silent
    mq.stop();
    mqUp = false;
    return;
  }
  if (!mqUp) return;
  if (now - mqLastPingMs > 20000) {
    mqLastPingMs = now;
    mqSendPacket(0xC0, nullptr, 0, nullptr, 0);
  }
  if (now - mqLastStatusMs > 10000 || !mqLastStatusMs) {
    mqLastStatusMs = now ? now : 1;
    mqPublish(String(MQTT_PREFIX) + "/status", statusJson(), true);
  }
}
#endif  // MQTT_ENABLE

#if defined(BRIDGE_UART_TEST)
// test build: exercise the apply path without WLAN/HTTP
static void testAutoSet() {
  static bool done = false;
  if (done || TEST_AUTOSET_AT_MS == 0 || millis() < (uint32_t)TEST_AUTOSET_AT_MS) return;
  if (state != ST_RUN || !controlsComplete()) return;
  done = true;
  beginSet();
  queueSet(controlIndex("onOff"), 1);
  queueSet(controlIndex("heatingPower"), 80);
  queueSet(controlIndex("targetTemperature"), 230);
  setPending = true;
  setQueuedMs = millis();
  lastSetResult = "eingereiht (Test)";
  logLine("Test: Schaltbefehl eingereiht");
}
#endif

// ---------------------------------------------------------------------------
// Status LED (RGB LED on the ESP32-S3-DevKitC-1; GPIO48 on v1.0, GPIO38 on v1.1)
//   red            no Wi-Fi
//   blue           Wi-Fi ok, no stove on USB
//   yellow         stove connected, registering / no recent answer
//   green          ready
//   green blinking command in progress
//   red blinking   last command not accepted (for 10 s)
// ---------------------------------------------------------------------------
#ifndef STATUS_LED_PIN
#if defined(BRIDGE_USB_DEVICE)
#define STATUS_LED_PIN 48
#else
#define STATUS_LED_PIN -1
#endif
#endif
#ifndef STATUS_LED_BRIGHTNESS
#define STATUS_LED_BRIGHTNESS 24  // 0..255, low to keep current and glare down
#endif
#if STATUS_LED_PIN >= 0
static void ledLoop() {
  static uint32_t lastMs = 0, failSinceMs = 0;
  static int lastCode = 0;
  static uint32_t lastColor = 0xFFFFFFFF;
  uint32_t now = millis();
  if (now - lastMs < 100) return;
  lastMs = now;
  int code = setResultCode();
  if (code != lastCode) {
    if (code == 3 || code == 5) failSinceMs = now ? now : 1;
    lastCode = code;
  }
  bool blinkOn = (now / 300) % 2;
  uint8_t r = 0, g = 0, b = 0;
  if (failSinceMs && now - failSinceMs < 10000) {
    if (blinkOn) r = 1;
  } else if (WiFi.status() != WL_CONNECTED) {
    r = 1;
  } else if (!linkUp()) {
    b = 1;
  } else if (!(state == ST_RUN && controlsComplete() && stoveFresh())) {
    r = 1; g = 1;
  } else if (setPending || verifyPending) {
    if (blinkOn) g = 1;
  } else {
    g = 1;
  }
  uint32_t color = (r << 16) | (g << 8) | b;
  if (color == lastColor) return;
  lastColor = color;
  const uint8_t L = STATUS_LED_BRIGHTNESS;
  neopixelWrite(STATUS_LED_PIN, r ? L : 0, g ? (r ? L * 2 / 3 : L) : 0, b ? L : 0);
}
#endif

// ---------------------------------------------------------------------------
void setup() {
#if defined(BRIDGE_USB_DEVICE)
  LOG_SERIAL.begin(115200);
  usbLink.onEvent(ARDUINO_USB_CDC_RX_OVERFLOW_EVENT, onUsbEvent);
  usbLink.begin();
  usbLink.setRxBufferSize(4096);
  USB.productName("RIKA Bridge");
  USB.manufacturerName("DIY");
  USB.begin();
#else
  Serial.setRxBufferSize(4096);
  Serial.begin(115200);  // UART0 = stove link in test mode
  Serial.onReceiveError([](hardwareSerial_error_t e) {
    if (e == UART_BUFFER_FULL_ERROR || e == UART_FIFO_OVF_ERROR) rxCorrupt = true;
  });
#endif
  logLine("RIKA Bridge Start");
  WiFi.mode(WIFI_STA);
#if defined(BRIDGE_USB_DEVICE)
  WiFi.setTxPower(WIFI_TX_POWER_START);
#endif
  WiFi.setHostname(BRIDGE_HOSTNAME);
  WiFi.setAutoReconnect(true);
  if (String(WIFI_SSID_OVERRIDE).length()) wifiApply(WIFI_SSID_OVERRIDE, WIFI_PASS_OVERRIDE);

#if HTTP_API_ENABLE
  server.on("/", pageRoot);
  server.on("/api/status", apiStatus);
  server.on("/api/get", apiGet);
  server.on("/api/set", apiSet);
  server.on("/api/log", apiLog);
  server.begin();
#endif
#if MQTT_ENABLE
  logHook = mqLog;
#endif
#if MODBUS_ENABLE
  mbServer.begin();
#endif
  setState(ST_WAIT_LINK);
}

void loop() {
  linkLoop();
  protocolLoop();
  wifiLoop();
#if defined(BRIDGE_UART_TEST)
  testAutoSet();
#endif
#if HTTP_API_ENABLE
  server.handleClient();
#endif
#if MQTT_ENABLE
  mqttLoop();
#endif
#if MODBUS_ENABLE
  modbusLoop();
#endif
#if STATUS_LED_PIN >= 0
  ledLoop();
#endif
  delay(1);
}
