# RIKA Bridge (unofficial)

> 🇩🇪 **Deutsche Anleitung: [README.de.md](README.de.md)**

Control an RIKA DOMO pellet stove from your own network, without the RIKA cloud.

An ESP32-S3 board replaces the stove's Wi-Fi stick. It speaks the stove's USB protocol and offers the data in your own network via Modbus TCP, MQTT or an optional HTTP API. Templates for the Loxone Miniserver are included.

> **Unofficial community project.** Not made, endorsed or supported by RIKA. The stove's safety functions remain in the stove controller and are not touched. You use this at your own risk. Keep the original stick so you can switch back at any time.

> **Status: early, tested on one stove.** Runs on an RIKA DOMO (software 2.29) since December 2026. Registration, Wi-Fi from the stove menu, reading all values and setting the heating power are confirmed on the stove display. Confirmed so far: `operatingMode` 0 = manual, `heatingPower` in %, `onOff` 1 = on. Not yet confirmed: operating modes 1 and 2 and most sensors. Other RIKA models and software versions are untested.

## How it works

The stove (software 2.29) acts as USB host. Its Wi-Fi stick is a USB CDC device that exchanges plain-text messages with the stove and relays them to the cloud. This bridge is a USB CDC device as well, but keeps everything local:

```
RIKA DOMO  ──USB──  ESP32-S3 bridge  ──Wi-Fi──  Modbus TCP / MQTT / HTTP  ──  Loxone, Home Assistant, ioBroker, scripts
```

- The bridge registers with the stove, polls controls and sensors every few seconds and keeps a copy.
- Set commands are checked against a whitelist and value ranges, sent to the stove and verified by reading the values back.
- Wi-Fi credentials come from the stove's own Wi-Fi menu, as with the original stick.

The protocol is described in [docs/PROTOCOL.md](docs/PROTOCOL.md).

## Hardware

- ESP32-S3-DevKitC-1 (tested build: N16R8, 16 MB flash). The board needs native USB.
- Connect the stove to the USB-C port labelled **USB** (native USB/OTG), not the one labelled UART/COM.
- Classic ESP32 boards (WROOM-32 with a USB-UART chip) cannot act as USB device and do not work on the stove. They are useful as test board with the simulator.
- The bridge is powered by the stove's USB port. The S3 starts Wi-Fi with reduced transmit power (`WIFI_TX_POWER_START`), because the start-up current spike can trigger a brownout reset on weak USB supplies.

### Status LED

The RGB LED of the DevKitC-1 (GPIO48, set `STATUS_LED_PIN 38` for board revision 1.1) shows the state:

| LED | Meaning |
|---|---|
| red | no Wi-Fi |
| blue | Wi-Fi ok, no stove on USB |
| yellow | stove connected, registering or no recent answer |
| green | ready |
| green blinking | command in progress |
| red blinking (10 s) | last command not accepted |

## Build and flash

Requires [PlatformIO](https://platformio.org/).

1. Copy `firmware/include/config.example.h` to `firmware/include/config.h`.
2. Switch on the interfaces you need (all are off by default):
   - `MODBUS_ENABLE 1` and `MODBUS_ALLOWED_IP` for Loxone or other Modbus clients
   - `MQTT_ENABLE 1` with `MQTT_HOST`, `MQTT_USER`, `MQTT_PASS` for a broker
   - `HTTP_API_ENABLE 1` with `API_KEY` (random letters and digits) for the status page and HTTP API. The S3 build refuses to compile the HTTP API without a key.
3. Build and flash the S3 firmware over the **UART/COM** port:

   ```
   cd firmware
   pio run -e s3 -t upload
   ```

4. Plug the bridge into the stove's USB port instead of the original stick.
5. Enter your Wi-Fi in the stove menu as usual. The bridge joins the network as `rika-ofen`.
6. Give it a fixed IP address in your router (DHCP reservation).

`config.h` is excluded from Git. Never publish it: it holds your keys, broker password and possibly Wi-Fi credentials.

## MQTT (optional)

The bridge connects out to your broker, so it opens no port for this. MQTT 3.1.1, QoS 0, no TLS.

| Topic | Content |
|---|---|
| `rika/available` | `online` / `offline` (retained, last will) |
| `rika/status` | status JSON with bridge state, all controls and sensors (retained, every 10 s) |
| `rika/log` | log lines (German) |
| `rika/set/<name>` | command, payload is a whole number, e.g. `rika/set/heatingPower` = `70` |
| `rika/set_error` | reason when a command was rejected |

Names and ranges are the same as in the table of settable values below. The prefix `rika` can be changed with `MQTT_PREFIX`. Give the bridge its own broker user that may only use this prefix.

## HTTP API (optional)

Off by default. With `HTTP_API_ENABLE 0` no web server is started. Every call needs `key=<API_KEY>`. Without a valid key the bridge answers 403.

| Endpoint | Purpose |
|---|---|
| `/` | Status page |
| `/api/status?key=…` | JSON with bridge state, all controls and sensors |
| `/api/get?name=onOff&key=…` | Single raw value as plain text |
| `/api/set?key=…&onOff=1&heatingPower=60` | Set one or more values |
| `/api/log?key=…` | Recent log lines (German) |

Settable values (whole numbers only, others are rejected with 400):

| Name | Range |
|---|---|
| `onOff` | 0–1 |
| `operatingMode` | 0–2 (0 manual – confirmed; 1 automatic, 2 comfort – to be confirmed) |
| `heatingPower` | 30–100 % |
| `targetTemperature` | 14–28 °C |
| `setBackTemperature` | 12–20 °C |
| `heatingTimesActiveForComfort` | 0–1 |
| `frostProtectionActive` | 0–1 |
| `frostProtectionTemperature` | 4–10 °C |

`/api/set` answers 503 while the bridge is not ready, i.e. not all stove values have been received yet or the stove has not sent anything for 45 seconds.

Numeric fields in `/api/status` for home automation systems:

- `ready`: 1 = commands accepted
- `linkOk`: 1 = stove connected via USB
- `setBusy`: 1 = a command is queued or being verified
- `setResultCode`: 0 none, 1 in progress, 2 confirmed by the stove, 3 not accepted, 4 unverified, 5 discarded

Temperatures in `controls` and sensor `s00` (room temperature, plausible on the test stove) are in tenths of a degree. 1024 means no room sensor.

## Modbus TCP (optional)

Set `MODBUS_ENABLE 1` and `MODBUS_ALLOWED_IP` (for example the IP of your Miniserver, several IPs separated by commas) in `config.h`. The bridge then also runs a Modbus TCP server on port 502. Modbus has no authentication, so connections from other addresses are refused.

| Input registers (FC4) | Holding registers (FC3/6/16) | Coils (FC1/5) |
|---|---|---|
| 0 ready | 0 heatingPower % | 0 stove ON (write 1 = pulse) |
| 1 linkOk | 1 targetTemperature °C | 1 stove OFF (write 1 = pulse) |
| 2 setBusy | 2 setBackTemperature °C | 2 heatingTimesActiveForComfort |
| 3 setResultCode | 3 operatingMode | 3 frostProtectionActive |
| 4 lastStoveMsgAgoS | 4 frostProtectionTemperature °C | |
| 5 onOff | | |
| 6 operatingMode | | |
| 7 heatingPower % | | |
| 8 targetTemperature (tenths of °C) | | |
| 9 setBackTemperature (tenths of °C) | | |
| 10 heatingTimesActiveForComfort | | |
| 11 frostProtectionActive | | |
| 12 frostProtectionTemperature (tenths of °C) | | |
| 13 room temperature (tenths of °C) | | |

Discrete inputs (FC2): 0 ready, 1 linkOk, 2 setBusy, 3 onOff, 4 heatingTimesActive, 5 frostProtectionActive. Writes outside the allowed range answer with exception 3, writes while the bridge is not ready with exception 6.

## Loxone

Two ways:

- **Modbus (one device, recommended):** `MB_….LxAddon` contains all sensors and actuators in a single template. Double-click the `.LxAddon` file to add it to Loxone Config, add a Modbus server (bridge IP, port 502) and insert the template below it as a predefined device. Tested in Loxone Config against the simulator.
- **HTTP (two devices):** a virtual output (commands) and a virtual HTTP input (status) template, described below.

`loxone/en` and `loxone/de` contain the templates. Every template comes in two formats with the same content: `.LxAddon` (package as used by the Loxone Library, opens in Loxone Config with a double-click) and `.xml` (for "Import template").

HTTP variant (needs `HTTP_API_ENABLE 1`):

1. Loxone Config → Virtual Outputs → Predefined devices → Import template → `VO_…xml`
2. Virtual Inputs → Import template → `VIU_…xml`
3. In each device's address, replace `BRIDGE_IP` and the key placeholder with your values. The key is entered only once per device.

Recommended setup for the app (tested):

- **On/off:** a *Switch* block. Connect its pulse outputs "On" to "Stove ON (pulse)" and "Off" to "Stove OFF (pulse)". Keep remanence on. The switch only knows what was switched through it; the real state is the sensor "Stove on".
- **Heating power:** an analog virtual input as slider, minimum 30, maximum 100, step 5, "Default value at start" off, connected to "Set heating power". Applies in manual mode.
- Show the stove values (stove on, heating power, room temperature) directly from the sensors.

Notes:

- Use "Stove ON" and "Stove OFF" as pulses only, so that a Miniserver restart can never switch the stove off.
- Loxone only polls Modbus sensors that are used in the program.
- Do not leave actuators unconnected on a page: Loxone writes their value (0) when the program is loaded. The bridge rejects 0 for heating power and temperatures, but for "Set operating mode" 0 is valid (manual) and switches the stove to manual. This was observed on the test stove.

## Testing without a stove

`tools/stove_sim.py` plays the stove side over a serial port. It models the stove's byte-wise intake, message parsing and value handling, and reports every message the real stove would reject or mishandle.

1. Flash the `test` build to a classic ESP32 board (link runs over the board's USB-UART):

   ```
   cd firmware
   pio run -e test -t upload
   ```

2. Run the simulator (needs `pip install pyserial`):

   ```
   python tools/stove_sim.py COM5 --seconds 300
   ```

For network tests set `WIFI_SSID_OVERRIDE` and `WIFI_PASS_OVERRIDE` in `config.h`. Clear them again before building for the stove, otherwise the bridge ignores the Wi-Fi set in the stove menu.

## Security

- The HTTP API needs an API key. Without it any device or web page in your network could switch the stove.
- Switch on only the interfaces you use. With Modbus or MQTT alone the bridge runs no web server.
- Modbus has no authentication: the bridge accepts Modbus connections from `MODBUS_ALLOWED_IP` only.
- MQTT and HTTP are unencrypted and meant for your home network. Do not expose the bridge to the internet.
- The stove's Wi-Fi password is never logged or shown by the bridge.

## License

MIT, see [LICENSE](LICENSE). RIKA, DOMO and firenet are trademarks of their respective owner and are used here only to describe compatibility.
