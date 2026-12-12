# RIKA DOMO local bridge (unofficial)

Control an RIKA DOMO pellet stove from your own network, without the RIKA cloud.

An ESP32-S3 board replaces the stove's Wi-Fi stick. It speaks the stove's USB protocol and offers a small local HTTP API. Templates for the Loxone Miniserver are included.

> **Unofficial community project.** Not made, endorsed or supported by RIKA. The stove's safety functions remain in the stove controller and are not touched. You use this at your own risk. Keep the original stick so you can switch back at any time.

> **Status: experimental.** Tested against the included stove simulator only. A test on a real stove is still pending. Control names and sensor meanings are not yet confirmed on the stove display.

## How it works

The stove (software 2.29) acts as USB host. Its Wi-Fi stick is a USB CDC device that exchanges plain-text messages with the stove and relays them to the cloud. This bridge is a USB CDC device as well, but keeps everything local:

```
RIKA DOMO  ──USB──  ESP32-S3 bridge  ──Wi-Fi──  HTTP API  ──  Loxone / browser / scripts
```

- The bridge registers with the stove, polls controls and sensors every few seconds and keeps a copy.
- Set commands are checked against a whitelist and value ranges, sent to the stove and verified by reading the values back.
- Wi-Fi credentials come from the stove's own Wi-Fi menu, as with the original stick.

The protocol is described in [docs/PROTOCOL.md](docs/PROTOCOL.md).

## Hardware

- ESP32-S3-DevKitC-1 (tested build: N16R8, 16 MB flash). The board needs native USB.
- Connect the stove to the USB-C port labelled **USB** (native USB/OTG), not the one labelled UART/COM.
- Classic ESP32 boards (WROOM-32 with a USB-UART chip) cannot act as USB device and do not work on the stove. They are useful as test board with the simulator.

## Build and flash

Requires [PlatformIO](https://platformio.org/).

1. Copy `firmware/include/config.example.h` to `firmware/include/config.h`.
2. Set `API_KEY` to a random string (letters and digits). The S3 build refuses to compile without a key.
3. Build and flash the S3 firmware over the **UART/COM** port:

   ```
   cd firmware
   pio run -e s3 -t upload
   ```

4. Plug the bridge into the stove's USB port instead of the original stick.
5. Enter your Wi-Fi in the stove menu as usual. The bridge joins the network as `rika-ofen`.
6. Give it a fixed IP address in your router (DHCP reservation).

`config.h` is excluded from Git. Never publish it: it holds your API key and possibly Wi-Fi credentials.

## HTTP API

Every call needs `key=<API_KEY>`. Without a valid key the bridge answers 403.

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
| `operatingMode` | 0–2 (0 manual, 1 automatic, 2 comfort, to be confirmed) |
| `heatingPower` | 30–100 % |
| `targetTemperature` | 14–28 °C |
| `setBackTemperature` | 12–20 °C |
| `heatingTimesActiveForComfort` | 0–1 |
| `frostProtectionActive` | 0–1 |
| `frostProtectionTemperature` | 4–10 °C |

`/api/set` answers 503 while the bridge is not ready, i.e. not all stove values have been received yet or the stove has not answered for 15 seconds.

Numeric fields in `/api/status` for home automation systems:

- `ready`: 1 = commands accepted
- `linkOk`: 1 = stove connected via USB
- `setBusy`: 1 = a command is queued or being verified
- `setResultCode`: 0 none, 1 in progress, 2 confirmed by the stove, 3 not accepted, 4 unverified, 5 discarded

Temperatures in `controls` and sensor `s00` (room temperature, to be confirmed) are in tenths of a degree. 1024 means no room sensor.

## Loxone

`loxone/en` and `loxone/de` contain a virtual output (commands) and a virtual HTTP input (status) template.

1. Loxone Config → Virtual Outputs → Predefined devices → Import template → `VO_…xml`
2. Virtual Inputs → Import template → `VIU_…xml`
3. In each device's address, replace `BRIDGE_IP` and the key placeholder with your values. The key is entered only once per device.

Use "Stove ON" and "Stove OFF" as pulses only, so that a Miniserver restart can never switch the stove off.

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

- Set an API key. Without it any device or web page in your network can switch the stove.
- The API is plain HTTP for use in your home network. Do not expose it to the internet.
- The stove's Wi-Fi password is never logged or shown by the bridge.

## License

MIT, see [LICENSE](LICENSE). RIKA, DOMO and firenet are trademarks of their respective owner and are used here only to describe compatibility.
