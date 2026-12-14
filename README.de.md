# RIKA Bridge (inoffiziell)

> 🇬🇧 **English version: [README.md](README.md)**

Einen RIKA DOMO Pelletofen aus dem eigenen Netz steuern, ohne die RIKA-Cloud.

Ein ESP32-S3-Board ersetzt den WLAN-Stick des Ofens. Es spricht das USB-Protokoll des Ofens und stellt die Daten im eigenen Netz bereit: per Modbus TCP, MQTT oder über eine optionale HTTP-API. Vorlagen für den Loxone Miniserver liegen bei.

> **Inoffizielles Community-Projekt.** Nicht von RIKA hergestellt, geprüft oder unterstützt. Die Sicherheitsfunktionen des Ofens bleiben in der Ofensteuerung und werden nicht angefasst. Die Nutzung erfolgt auf eigene Gefahr. Den Originalstick aufbewahren, damit jederzeit zurückgewechselt werden kann.

> **Stand: früh, an einem Ofen getestet.** Läuft seit Dezember 2026 an einem RIKA DOMO (Software 2.29). Anmeldung, WLAN aus dem Ofenmenü, Lesen aller Werte und Stellen der Heizleistung sind an der Ofenanzeige bestätigt. Bisher bestätigt: `operatingMode` 0 = Manuell, `heatingPower` in %, `onOff` 1 = ein. Noch nicht bestätigt: Betriebsarten 1 und 2 und die meisten Sensoren. Andere RIKA-Modelle und Software-Stände sind ungetestet.

## Funktionsweise

Der Ofen (Software 2.29) ist USB-Host. Sein WLAN-Stick ist ein USB-CDC-Gerät, das Klartext-Nachrichten mit dem Ofen austauscht und sie an die Cloud weiterreicht. Die Bridge ist ebenfalls ein USB-CDC-Gerät, behält aber alles im eigenen Netz:

```
RIKA DOMO  ──USB──  ESP32-S3-Bridge  ──WLAN──  Modbus TCP / MQTT / HTTP  ──  Loxone, Home Assistant, ioBroker, Skripte
```

- Die Bridge meldet sich am Ofen an, fragt Stellwerte und Sensoren alle paar Sekunden ab und hält eine Kopie.
- Schaltbefehle werden gegen eine feste Liste und Wertebereiche geprüft, an den Ofen geschickt und durch Rücklesen der Werte bestätigt.
- Die WLAN-Zugangsdaten kommen wie beim Originalstick aus dem WLAN-Menü des Ofens.

Das Protokoll ist in [docs/PROTOCOL.md](docs/PROTOCOL.md) beschrieben (englisch).

## Hardware

- ESP32-S3-DevKitC-1 (getestete Ausführung: N16R8, 16 MB Flash). Das Board braucht natives USB.
- Der Ofen kommt an den USB-C-Anschluss mit der Beschriftung **USB** (natives USB/OTG), nicht an den mit UART/COM.
- Klassische ESP32-Boards (WROOM-32 mit USB-UART-Chip) können kein USB-Gerät sein und funktionieren am Ofen nicht. Als Testboard mit dem Simulator sind sie brauchbar.
- Die Bridge bekommt ihren Strom aus dem USB-Anschluss des Ofens. Das S3 startet das WLAN mit verringerter Sendeleistung (`WIFI_TX_POWER_START`), weil der Stromstoß beim Start an schwachen USB-Anschlüssen sonst einen Unterspannungs-Neustart auslösen kann.

### Status-LED

Die RGB-LED des DevKitC-1 (GPIO48, bei Board-Revision 1.1 `STATUS_LED_PIN 38` setzen) zeigt den Zustand:

| LED | Bedeutung |
|---|---|
| rot | kein WLAN |
| blau | WLAN ok, kein Ofen am USB |
| gelb | Ofen verbunden, Anmeldung läuft oder keine aktuelle Antwort |
| grün | bereit |
| grün blinkend | Schaltbefehl läuft |
| rot blinkend (10 s) | letzter Befehl nicht übernommen |

## Bauen und Flashen

Benötigt [PlatformIO](https://platformio.org/).

1. `firmware/include/config.example.h` nach `firmware/include/config.h` kopieren.
2. Die benötigten Schnittstellen einschalten (standardmäßig sind alle aus):
   - `MODBUS_ENABLE 1` und `MODBUS_ALLOWED_IP` für Loxone oder andere Modbus-Clients
   - `MQTT_ENABLE 1` mit `MQTT_HOST`, `MQTT_USER`, `MQTT_PASS` für einen Broker
   - `HTTP_API_ENABLE 1` mit `API_KEY` (zufällige Buchstaben und Ziffern) für Statusseite und HTTP-API. Die S3-Firmware lässt sich mit HTTP-API ohne Schlüssel nicht bauen.
3. Die S3-Firmware über den Anschluss **UART/COM** bauen und flashen:

   ```
   cd firmware
   pio run -e s3 -t upload
   ```

4. Die Bridge anstelle des Originalsticks in den USB-Anschluss des Ofens stecken.
5. Das WLAN wie gewohnt im Ofenmenü eintragen. Die Bridge meldet sich im Netz als `rika-ofen`.
6. Im Router eine feste IP-Adresse vergeben (DHCP-Reservierung).

`config.h` ist von Git ausgeschlossen. Nie veröffentlichen: Die Datei enthält Schlüssel, das Broker-Passwort und eventuell WLAN-Zugangsdaten.

## MQTT (optional)

Die Bridge verbindet sich selbst mit dem Broker und öffnet dafür keinen Port. MQTT 3.1.1, QoS 0, ohne TLS.

| Topic | Inhalt |
|---|---|
| `rika/available` | `online` / `offline` (retained, Last Will) |
| `rika/status` | Status-JSON mit Zustand der Bridge, allen Stellwerten und Sensoren (retained, alle 10 s) |
| `rika/log` | Logzeilen |
| `rika/set/<name>` | Befehl, Payload ist eine ganze Zahl, z. B. `rika/set/heatingPower` = `70` |
| `rika/set_error` | Grund, wenn ein Befehl abgelehnt wurde (englisch) |

Namen und Bereiche entsprechen der Tabelle der setzbaren Werte weiter unten. Das Präfix `rika` lässt sich mit `MQTT_PREFIX` ändern. Die Bridge sollte einen eigenen Broker-Benutzer bekommen, der nur dieses Präfix verwenden darf.

## HTTP-API (optional)

Standardmäßig aus. Mit `HTTP_API_ENABLE 0` startet kein Webserver. Jeder Aufruf braucht `key=<API_KEY>`. Ohne gültigen Schlüssel antwortet die Bridge mit 403.

| Adresse | Zweck |
|---|---|
| `/` | Statusseite |
| `/api/status?key=…` | JSON mit Zustand der Bridge, allen Stellwerten und Sensoren |
| `/api/get?name=onOff&key=…` | Einzelner Rohwert als Text |
| `/api/set?key=…&onOff=1&heatingPower=60` | Einen oder mehrere Werte setzen |
| `/api/log?key=…` | Letzte Logzeilen |

Setzbare Werte (nur ganze Zahlen, alles andere wird mit 400 abgelehnt):

| Name | Bedeutung | Bereich |
|---|---|---|
| `onOff` | Ofen aus/ein | 0–1 |
| `operatingMode` | Betriebsart | 0–2 (0 Manuell – bestätigt; 1 Automatik, 2 Komfort – noch zu bestätigen) |
| `heatingPower` | Heizleistung | 30–100 % |
| `targetTemperature` | Zieltemperatur | 14–28 °C |
| `setBackTemperature` | Absenktemperatur | 12–20 °C |
| `heatingTimesActiveForComfort` | Heizzeiten aktiv | 0–1 |
| `frostProtectionActive` | Frostschutz aktiv | 0–1 |
| `frostProtectionTemperature` | Frostschutztemperatur | 4–10 °C |

`/api/set` antwortet mit 503, solange die Bridge nicht bereit ist. Das ist der Fall, wenn noch nicht alle Werte vom Ofen empfangen wurden oder der Ofen seit 45 Sekunden nichts gesendet hat.

Zahlenfelder in `/api/status` für Hausautomations-Systeme:

- `ready`: 1 = Befehle werden angenommen
- `linkOk`: 1 = Ofen per USB verbunden
- `setBusy`: 1 = ein Befehl ist eingereiht oder wird geprüft
- `setResultCode`: 0 keiner, 1 läuft, 2 vom Ofen bestätigt, 3 nicht übernommen, 4 ungeprüft, 5 verworfen

Temperaturen in `controls` und der Sensor `s00` (Raumtemperatur, am Testofen plausibel) sind in Zehntelgrad angegeben. 1024 bedeutet: kein Raumfühler.

## Modbus TCP (optional)

In `config.h` `MODBUS_ENABLE 1` und `MODBUS_ALLOWED_IP` setzen (zum Beispiel die IP des Miniservers, mehrere Adressen durch Komma getrennt). Die Bridge betreibt dann einen Modbus-TCP-Server auf Port 502. Modbus kennt keine Anmeldung, deshalb werden Verbindungen von anderen Adressen abgewiesen.

| Input-Register (FC4) | Holding-Register (FC3/6/16) | Coils (FC1/5) |
|---|---|---|
| 0 ready | 0 heatingPower % | 0 Ofen EIN (1 schreiben = Impuls) |
| 1 linkOk | 1 targetTemperature °C | 1 Ofen AUS (1 schreiben = Impuls) |
| 2 setBusy | 2 setBackTemperature °C | 2 heatingTimesActiveForComfort |
| 3 setResultCode | 3 operatingMode | 3 frostProtectionActive |
| 4 lastStoveMsgAgoS (Sekunden seit letzter Ofenmeldung) | 4 frostProtectionTemperature °C | |
| 5 onOff | | |
| 6 operatingMode | | |
| 7 heatingPower % | | |
| 8 targetTemperature (Zehntelgrad) | | |
| 9 setBackTemperature (Zehntelgrad) | | |
| 10 heatingTimesActiveForComfort | | |
| 11 frostProtectionActive | | |
| 12 frostProtectionTemperature (Zehntelgrad) | | |
| 13 Raumtemperatur (Zehntelgrad) | | |

Discrete Inputs (FC2): 0 ready, 1 linkOk, 2 setBusy, 3 onOff, 4 heatingTimesActive, 5 frostProtectionActive. Schreibzugriffe außerhalb des erlaubten Bereichs werden mit Exception 3 beantwortet, Schreibzugriffe bei nicht bereiter Bridge mit Exception 6.

## Loxone

Zwei Wege:

- **Modbus (ein Gerät, empfohlen):** `MB_….LxAddon` enthält alle Sensoren und Aktoren in einer Vorlage. Die `.LxAddon`-Datei per Doppelklick in Loxone Config aufnehmen, einen Modbus-Server anlegen (IP der Bridge, Port 502) und die Vorlage darunter als vordefiniertes Gerät einfügen. In Loxone Config gegen den Simulator getestet.
- **HTTP (zwei Geräte):** je eine Vorlage für einen virtuellen Ausgang (Befehle) und einen virtuellen HTTP-Eingang (Status), siehe unten.

Die Vorlagen liegen in `loxone/de` (deutsch) und `loxone/en` (englisch). Jede Vorlage gibt es in zwei Formaten mit gleichem Inhalt: `.LxAddon` (Paket wie in der Loxone Library, öffnet sich per Doppelklick in Loxone Config) und `.xml` (für „Vorlage importieren“).

HTTP-Variante (braucht `HTTP_API_ENABLE 1`):

1. Loxone Config → Virtuelle Ausgänge → Vordefinierte Geräte → Vorlage importieren → `VO_…xml`
2. Virtuelle Eingänge → Vorlage importieren → `VIU_…xml`
3. In der Adresse beider Geräte `BRIDGE_IP` und den Platzhalter für den Schlüssel durch die eigenen Werte ersetzen. Der Schlüssel wird pro Gerät nur einmal eingetragen.

Empfohlene Einrichtung für die App (getestet):

- **Ein/Aus:** ein Baustein *Schalter*. Seinen Impuls-Ausgang „Ein“ mit „Ofen EIN (Impuls)“ verbinden, „Aus“ mit „Ofen AUS (Impuls)“. Remanenz eingeschaltet lassen. Der Schalter kennt nur, was über ihn geschaltet wurde; den echten Zustand zeigt der Sensor „Ofen ein“.
- **Heizleistung:** ein analoger virtueller Eingang als Schieberegler, Minimum 30, Maximum 100, Schrittweite 5, „Standardwert bei Start“ aus, verbunden mit „Heizleistung setzen“. Wirkt im manuellen Betrieb.
- Die Ofenwerte (Ofen ein, Heizleistung, Raumtemperatur) direkt über die Sensoren anzeigen.

Hinweise:

- „Ofen EIN“ und „Ofen AUS“ nur als Impuls verwenden, damit ein Neustart des Miniservers den Ofen nie ausschalten kann.
- Loxone fragt nur Modbus-Sensoren ab, die im Programm verwendet werden.
- Aktoren nicht unbeschaltet auf einer Seite liegen lassen: Loxone schreibt beim Laden des Programms ihren Wert (0). Bei Heizleistung und Temperaturen lehnt die Bridge die 0 ab, bei „Betriebsart setzen“ ist 0 aber gültig (Manuell) und stellt den Ofen auf Manuell. Das ist am Testofen so passiert.

## Testen ohne Ofen

`tools/stove_sim.py` spielt die Ofenseite über eine serielle Schnittstelle. Der Simulator bildet die byteweise Annahme, das Zerlegen der Nachrichten und die Werteprüfung des Ofens nach und meldet jede Nachricht, die der echte Ofen ablehnen oder falsch verarbeiten würde.

1. Die `test`-Firmware auf ein klassisches ESP32-Board flashen (die Verbindung läuft über den USB-UART des Boards):

   ```
   cd firmware
   pio run -e test -t upload
   ```

2. Den Simulator starten (braucht `pip install pyserial`):

   ```
   python tools/stove_sim.py COM5 --seconds 300
   ```

Für Netzwerktests `WIFI_SSID_OVERRIDE` und `WIFI_PASS_OVERRIDE` in `config.h` setzen. Vor dem Bauen für den Ofen wieder leeren, sonst ignoriert die Bridge das im Ofenmenü eingetragene WLAN.

## Sicherheit

- Die HTTP-API braucht einen Schlüssel. Ohne ihn könnte jedes Gerät und jede Webseite im eigenen Netz den Ofen schalten.
- Nur die Schnittstellen einschalten, die benutzt werden. Mit Modbus oder MQTT allein läuft auf der Bridge kein Webserver.
- Modbus kennt keine Anmeldung: Die Bridge nimmt Modbus-Verbindungen nur von `MODBUS_ALLOWED_IP` an.
- MQTT und HTTP sind unverschlüsselt und für das Heimnetz gedacht. Die Bridge nicht aus dem Internet erreichbar machen.
- Das WLAN-Passwort des Ofens wird von der Bridge nie protokolliert oder angezeigt.

## Lizenz

MIT, siehe [LICENSE](LICENSE). RIKA, DOMO und firenet sind Marken ihres jeweiligen Inhabers und werden hier nur zur Beschreibung der Kompatibilität verwendet.
