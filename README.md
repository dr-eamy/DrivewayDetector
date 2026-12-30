# Driveway Detector

Firmware for an AI Thinker ESP32-CAM that provides a local driveway camera
dashboard and reports nearby Bluetooth and Wi-Fi activity. It is intended for
your own property. It detects radio transmissions, not people, and cannot
guarantee that every device will be seen.

## What it does

- Hosts a live web dashboard with BLE and Wi-Fi counts, device lists, and an
  event log.
- Scans for BLE advertisers in five-second scans. The list can show a broadcast
  name, address, signal strength, and address type.
- Listens for Wi-Fi packets on the channel used by the connected router. It
  shows recently observed device addresses, signal strength, and last-seen
  time. Up to 20 addresses are kept in RAM for one minute after their last
  packet.
- Captures photos on request and keeps the three latest images in RAM. A
  qualifying BLE detection can also send an alert and photo through Telegram.
- Can publish qualifying BLE detections to an MQTT broker.

## Wi-Fi and BLE limitations

The Wi-Fi list is **not a list of access points or devices connected to your
router**. The ESP32 listens passively for Wi-Fi packets. It stays on the
connected router's 2.4 GHz channel so the dashboard can remain online; it does
not hop across channels. A device must transmit on that channel to be noticed.
Phones may use changing private MAC addresses, and Wi-Fi packets do not provide
friendly device names.

The BLE list contains advertisers heard in the latest scan. Devices that are
not advertising will not appear. Names are shown only when a device broadcasts
one, and private BLE addresses can also change.

These counts are approximate detections, not reliable identification or a
precise count of people or physical devices.

## Hardware and software

- AI Thinker ESP32-CAM board (the firmware uses the `esp32cam` PlatformIO
  environment).
- A 2.4 GHz Wi-Fi network.
- VS Code with the PlatformIO extension, or the PlatformIO CLI.
- A USB-to-serial adapter for uploading, with the correct port selected in
  `platformio.ini` (`COM7` is the current setting).

## Configure credentials

The firmware requires `include/secrets.h`, but the real file is intentionally
ignored by Git so your credentials stay out of the repository. Start with the
placeholder template:

```powershell
Copy-Item include\secrets.example.h include\secrets.h
```

Edit `include/secrets.h` and set:

- `WIFI_SSID` and `WIFI_PASSWORD` for your 2.4 GHz network.
- `TELEGRAM_BOT_TOKEN` and `TELEGRAM_CHAT_ID` if you want Telegram alerts.
- `MQTT_SERVER`, `MQTT_PORT`, `MQTT_USER`, `MQTT_PASSWORD`, and `MQTT_TOPIC`
  for your MQTT broker.

The template values are not working credentials. Telegram and MQTT will not
connect until configured. Never commit or share your real `secrets.h`.

## Build and upload

From the project folder, build the firmware:

```powershell
pio run -e esp32cam
```

Connect the ESP32-CAM and upload it:

```powershell
pio run -e esp32cam -t upload
```

If your serial adapter uses a different port, change `upload_port` in
`platformio.ini` before uploading.

## Open the dashboard

After the board starts and joins Wi-Fi, open:

```text
http://drivewaydetector.local
```

If that name does not resolve on your network, use the IP address assigned to
the ESP32-CAM by your router.

The dashboard is unauthenticated and intended for a trusted local network.
Do not expose it directly to the internet or forward its HTTP port.

## Data and privacy

The Wi-Fi device list and recent camera images are held in RAM and are cleared
when the ESP32-CAM restarts. Wi-Fi entries expire after one minute without a
new packet. BLE addresses appear in the latest scan, and qualifying BLE alert
addresses are sent to the configured Telegram and MQTT services.
