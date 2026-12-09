# Flight Radar-D & Clock 2.1.27 + FR24 Live Feed

Sketch: `Flight_Radar_D_Clock_2_1_27.ino`. The folder name, sketch filename and firmware version are intentionally aligned.

This release is based on the exact 2.1.26 source snapshot. The maximum radar scale and FR24 source radius are limited to **500 nautical miles (926 km)**. Available scales: 6, 10, 20, 50, 100, 200, 400 and 926 km; custom scale is capped at 926 km.

A one-time settings migration applies these defaults on first boot after updating, including devices that already have saved settings:
- **FR24 Live Feed:** enabled, 12-second polling interval (minimum 10 seconds).
- **FR24 Standard API:** source enabled; primary endpoint `37.193.131.4:8765` enabled; alternative endpoint `37.193.131.4:8766` enabled. Poll interval: 10 seconds by default.
- **fr24-rest-Test:** disabled, 60-second polling interval.

The two Standard API endpoints are enabled together in configuration, but the existing scheduler uses them as ordered failover: it tries the primary endpoint first and tries the alternative only if the primary request fails. While FR24 Live Feed is healthy it runs as the leading source and pauses other aircraft providers; if it misses its expected response window, FR24 Standard is tried, followed by fr24-rest-Test if enabled, then the other enabled sources. When Live Feed responds again, it takes over. After enabling Live Feed or booting, it is given 15 seconds for its first response.

Aircraft-label defaults and MAC protection behavior are inherited from 2.1.26. Existing source and range preferences are migrated once to the values above; after that, the user can edit them in the web interface. Default protected access point: SSID `RADAR`, password `11223344`.

Open this folder's `.ino` file in Arduino IDE. Select the ESP32-C3 board and settings used for release 1.1.186. This folder contains source files only; Arduino compilation and physical-device verification have not been performed.

Version policy: see [VERSIONING.md](VERSIONING.md).
