# Stove ↔ stick protocol (RIKA DOMO, stove software 2.29)

Reconstructed for interoperability. Not an official specification; details may differ on other stove software versions.

## Link

- The stove is USB host, the stick a USB CDC device. The stove never sets DTR.
- Messages are plain text with **no terminator**.
- The stove reads one byte per handler call and processes the buffer about 100 calls after the last byte. Its receive buffer holds 2 KB.
- **Only one command per received buffer is executed.** If two messages arrive back to back, the second is lost. The stick must leave a pause after each message that grows with its length.

## Handshake

```
stick → stove   GET_CDCDEVICE_VERSION=0; bl_version=100; app_version=201; app_revision=1; cdc_device=3; 
stove → stick   GET_CDCDEVICE_VERSION_FINISHED
```

The stove accepts device type 3 only with app version 201, type 1 only with 112.

```
stick → stove   POST_CDCDEVICE_STATUS
stove → stick   POST_CDCDEVICE_STATUS=0;\n  followed by 12 integers and 7 strings, one per line
```

The strings are id, token, protocol, SSID, Wi-Fi key, IP and MAC. For device type 3 the SSID is hex-encoded (uppercase). Device type 3 adds an update-dialogue integer. Before the version handshake the stove answers `GET_CDCDEVICE_VERSION_UNFINISHED`. That answer after a stove restart tells the stick to start over.

## Registration

```
stick → stove   GET_CONTROLS=0; revision=0; onOff=0; ... (38 entries)
stick → stove   GET_SENSORS=0; s00=0; s01=0; ... (88 entries)
```

With flag 0 the stove stores the names and starts a full refresh. Entries are handled **by position**, the names are labels only (max. 31 characters).

## Polling

```
stick → stove   GET_REVISION=<rssi>; controls=<revision>; sensors=0; 
stick → stove   TRANSFER_COMPLETED
stove → stick   POST_CONTROLS=0; name=value; ...    (if controls are pending)
                POST_SENSORS=0; name=value; ...     (otherwise)
```

`GET_REVISION` lets the stove refresh its tables from its current state and decide which values to send. Changed controls are sent first, sensors on the next `TRANSFER_COMPLETED`. The stove sends a full sensor set about every 30 polls, otherwise a priority subset.

## Setting values

```
stick → stove   GET_CONTROLS=1; revision=<rev+1>; onOff=1; ... (all 38 entries)
```

With a non-zero flag the stove applies **all 38 values by position**, so the stick sends its latest copy with only the intended values changed. The stove ignores the apply while it still has controls or sensors waiting to be sent. The bridge therefore applies only directly after both `TRANSFER_COMPLETED` answers, then reads the controls back to verify.

## Control positions

| Pos. | Label | Value |
|---|---|---|
| 0 | revision | counter |
| 1 | onOff | 0/1 |
| 2 | operatingMode | 0–2 |
| 3 | heatingPower | % |
| 4 | targetTemperature | tenths of °C, whole degrees only |
| 5 | bakeTemperature | fixed 180 |
| 6 | ecoMode | fixed 0 |
| 7–20 | heating times | integers |
| 21 | heatingTimesActiveForComfort | 0/1 |
| 22 | setBackTemperature | tenths of °C |
| 23–28 | convection fans | |
| 29 | frostProtectionActive | 0/1 |
| 30 | frostProtectionTemperature | tenths of °C |
| 31 | temperatureOffset | signed |
| 32 | RoomPowerRequest | signed |
| 33–37 | debug | |

Labels follow the names used by the public RIKA cloud API and are not yet confirmed on a real stove. Of the sensors only `s00` is identified so far (room temperature in tenths of °C, 1024 = no sensor).

## Wi-Fi scan

When the user starts a network search in the stove menu, the stove asks for a network list:

```
stick → stove   GET_NETWORKS=0\n<SSID>=<RSSI>\n...
```

SSIDs hex-encoded for type 3 (inferred), 2–62 characters, RSSI −99…−1, at most 16 networks.
