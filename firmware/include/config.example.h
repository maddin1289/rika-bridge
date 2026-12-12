#pragma once
// ---------------------------------------------------------------------------
// User configuration
// ---------------------------------------------------------------------------

// WLAN: by default the bridge uses the SSID/password that the stove hands over
// (entered in the stove's WLAN menu). To override, set both values here.
#define WIFI_SSID_OVERRIDE ""
#define WIFI_PASS_OVERRIDE ""

// Hostname (mDNS: http://rika-ofen.local/)
#define BRIDGE_HOSTNAME "rika-ofen"

// API key for the HTTP API (only used with HTTP_API_ENABLE 1): every /api/... call needs &key=<API_KEY>.
// Strongly recommended: without it any device or web page in the LAN can switch the stove.
#define API_KEY ""

// Identity reported to the stove. The stove accepts cdc_device 3 only with
// app_version 201 ("WIFI ESP32 Version OK"), cdc_device 1 only with 112.
#define CDC_DEVICE_TYPE 3
#define CDC_BL_VERSION 100
#define CDC_APP_VERSION 201
#define CDC_APP_REVISION 1

// Send our own WLAN status (RSSI, IP, ...) to the stove for its WLAN menu (also needed
// for "search networks" in the stove menu). Format reconstructed, untested -> off.
#define SEND_CDC_STATUS 0

// Timing. The stove takes one byte per handler call and processes a message about
// 100 calls after the last byte, so the pause after a message grows with its length.
#define POLL_INTERVAL_MS 2000
#define GAP_BASE_MS 300
#define GAP_PER_BYTE_US 2000
#define STATUS_INTERVAL_MS 30000  // POST_CDCDEVICE_STATUS, always answered -> keep-alive
#define WATCHDOG_MS 120000        // no message from the stove -> restart handshake
#define SET_EXPIRE_MS 30000       // queued set command older than this is dropped
#define VERIFY_TIMEOUT_MS 30000

// Test build only (UART link to the PC simulator, no WLAN): queue a set command
// automatically after this time to exercise the apply path. 0 = off.
#define TEST_AUTOSET_AT_MS 0

// Modbus TCP server for the combined Loxone Modbus template (port 502).
// Modbus has no authentication: only these IPs may connect (comma separated, e.g. your Miniserver).
#define MODBUS_ENABLE 0
#define MODBUS_ALLOWED_IP ""

// HTTP API and status page (port 80). Off by default; needs API_KEY when switched on.
#define HTTP_API_ENABLE 0

// MQTT client (MQTT 3.1.1, no TLS): status, log and commands via your broker.
#define MQTT_ENABLE 0
#define MQTT_HOST ""
#define MQTT_PORT 1883
#define MQTT_USER ""
#define MQTT_PASS ""
#define MQTT_PREFIX "rika"
