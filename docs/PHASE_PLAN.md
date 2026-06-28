# YATRI Phased Build Plan

This project should be built in controlled phases instead of generating the entire GPS/RFID/attendance platform at once.

## Phase 1 - Firmware Foundation

Goal: make the ESP32 firmware boot safely and expose stable device primitives.

Exit criteria:

- Hardware pins match the project brief.
- Wi-Fi credentials are not hardcoded in source or sdkconfig defaults.
- First boot starts the `Tracker_Setup` access point with password `12345678`.
- The provisioning portal saves Wi-Fi, optional MQTT, and device-name settings to NVS.
- Future boots use saved NVS settings.
- Holding BOOT/GPIO0 for 10 seconds clears NVS settings and restarts provisioning.
- GPS and IMU telemetry still build into the existing packet contract.

## Phase 2 - MQTT Contract

Goal: formalize device-to-cloud messages before expanding services.

Exit criteria:

- Topics are documented and versioned: `tracker/status`, `tracker/gps`, `tracker/rfid`, `tracker/attendance`, `tracker/mpu9250`, `tracker/events`.
- Last Will and Testament publishes offline state.
- Heartbeat publishes every 30 seconds.
- Backend accepts both current aggregate telemetry and the split topic contract during migration.
- Payload validation rejects malformed or out-of-order data.

## Phase 3 - Backend Services

Goal: replace in-memory/file-backed state with durable APIs.

Exit criteria:

- MongoDB models exist for devices, users, RFID cards, attendance, GPS points, motion samples, and events.
- REST APIs support registration, lookup, history, and attendance queries.
- MQTT ingestion persists data and broadcasts real-time updates.
- Environment configuration is documented for local and production deployments.

## Phase 4 - Frontend Dashboard

Goal: build the operator experience after the data contracts are stable.

Exit criteria:

- Dashboard shows live map, device health, RFID detection, attendance records, and motion events.
- Unknown-card workflow supports register or ignore.
- Views are responsive and usable on desktop and mobile.
- UI uses backend APIs instead of local-only state.
