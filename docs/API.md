# API Reference

## Authentication

- POST /api/auth/login
- POST /api/auth/refresh
- POST /api/auth/logout
- GET /api/auth/me

## Telemetry and Health

- GET /api/health
- GET /api/status
- GET /api/alerts
- GET /api/history

## Devices

- GET /api/devices
- POST /api/devices/:deviceId/restart
- POST /api/devices/:deviceId/reset-wifi

## GPS

- GET /api/gps/current
- GET /api/gps/history

## Attendance

- GET /api/attendance
- GET /api/attendance/export?format=csv|excel|pdf

## RFID

- GET /api/rfid/users
- POST /api/rfid/users
- PUT /api/rfid/users/:uid
- DELETE /api/rfid/users/:uid

## Motion and Logs

- GET /api/motion/events
- GET /api/events
- GET /api/system/logs

## Wi-Fi provisioning command

- POST /api/wifi
