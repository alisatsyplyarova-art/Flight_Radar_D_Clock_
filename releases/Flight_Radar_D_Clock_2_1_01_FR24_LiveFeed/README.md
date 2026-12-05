# Flight Radar-D & Clock 2.1.01 + FR24 Live Feed

This release candidate is based on Flight Radar-D & Clock 1.1.186 and adds FR24 Live Feed as an experimental source under **Beta API**.

## Contents

- Firmware sketch and configuration
- FR24 Live Feed gRPC-Web/Protobuf transport modules
- Radar map and airport data

## Arduino IDE

Open `Flight_Radar_D_Clock_2_1_01_FR24_LiveFeed.ino` from this directory. Select the ESP32-C3 board and the same libraries and board settings used for the 1.1.186 release. The sketch expects the sibling `.h` and `.cpp` files in this directory.

The default protected access point is `RADAR` with password `11223344`.

After flashing, configure the experimental source from **Beta API → FR24 Live Feed**. Polling interval is 10–3600 seconds. When enabled, this source runs standalone and pauses other aircraft providers.

This GitHub branch contains source files only. The 2.1.01 integration has not yet been compiled or verified on the device; the earlier transport PoC was verified separately.
