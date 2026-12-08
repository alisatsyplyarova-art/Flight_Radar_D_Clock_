# Flight Radar-D & Clock 2.1.26 + FR24 Live Feed

Sketch: `Flight_Radar_D_Clock_2_1_26.ino`. The folder name, sketch filename and firmware version are intentionally aligned.

This release is based on 2.1.24. By default, aircraft labels show only callsign, speed and route (departure > arrival, when known), plus aircraft type. Altitude, heading, distance, ICAO, flight number, registration, ground/air status and position age are disabled by default. Existing devices receive this default once on first boot after updating; settings remain editable in the web interface. MAC protection remains configurable in config.h. FR24 Live Feed is configured under **Beta API** and polls at 10–3600 seconds. The beta sources (FR24 Live Feed, FR24 Standard, FR24 REST) are limited to 1000 nautical miles (1852 km) from the radar centre; the radar scale itself is limited to 1000 km. While FR24 Live Feed answers on time (no later than its interval plus 10 seconds) it runs alone and the other providers are not polled. If it has not answered for more than 10 seconds past the expected time, the beta sources are polled first, FR24 Standard and then FR24 REST (each if enabled), then the other enabled providers in the usual order; if a source does not answer, the next cycle takes the next source. When Live Feed answers again it takes over alone. After it is enabled or the device boots it is given 15 seconds for the first answer.

Default protected access point: SSID `RADAR`, password `11223344`.

Open this folder's `.ino` file in Arduino IDE. Select the ESP32-C3 board and settings used for release 1.1.186. Includes chunked instruction output, HTML download and browser printing. Source files only; not compiled or verified on-device.

Version policy: see [VERSIONING.md](VERSIONING.md).
