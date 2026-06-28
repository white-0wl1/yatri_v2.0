# Deployment Guide

## Docker Compose

```bash
docker compose up --build -d
```

The stack exposes:

- Backend: http://localhost:3000
- Frontend: http://localhost:8080
- MongoDB: mongodb://localhost:27017
- Mosquitto: mqtt://localhost:1883

## Production Notes

- Replace the default JWT and admin credentials before deployment.
- Use TLS termination in front of the frontend and backend.
- Configure MongoDB authentication and backups.
- Keep the ESP32 firmware configured with the broker and Wi-Fi settings from the provisioning portal.
