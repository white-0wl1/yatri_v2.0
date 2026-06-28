# Installation Guide

## Prerequisites

- Node.js 20+
- MongoDB 7+
- Mosquitto MQTT broker
- ESP-IDF toolchain for firmware builds

## Backend

```bash
cd "backend 2"
npm install
cp .env.example .env
npm start
```

## Frontend

The dashboard is served directly by the backend from the root route. For a containerized deployment, use Docker Compose.
