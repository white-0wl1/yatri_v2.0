# Architecture Overview

```mermaid
flowchart LR
  ESP32[ESP32 Firmware] --> MQTT[MQTT Broker]
  MQTT --> Backend[Node.js Backend]
  Backend --> Mongo[MongoDB]
  Backend --> Socket[Socket.IO Clients]
  Socket --> Dashboard[Real-time Dashboard]
  Dashboard --> Admin[Operators]
```

## Components

- ESP32 firmware handles GPS, RFID, IMU, provisioning, and telemetry publishing.
- MQTT broker routes device status, GPS, attendance, IMU, and event topics.
- Node.js backend ingests telemetry, stores records, exposes REST APIs, and streams updates to the dashboard.
- MongoDB stores devices, users, attendance, GPS history, motion events, RFID events, and logs.
- The dashboard provides real-time monitoring, registration workflows, attendance history, and motion analytics.
