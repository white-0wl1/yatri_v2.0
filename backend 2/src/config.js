require('dotenv').config();

module.exports = {
  PORT: Number(process.env.PORT || 3000),
  HOST: process.env.HOST || '0.0.0.0',
  MONGODB_URI: process.env.MONGODB_URI || process.env.YATRI_MONGODB_URI || '',
  DB_NAME: process.env.DB_NAME || 'yatri',
  MQTT_URI: process.env.YATRI_MQTT_URI || process.env.MQTT_BROKER_URI || 'mqtt://broker.hivemq.com:1883',
  MQTT_ROOT: process.env.YATRI_TRACKER_ROOT || 'tracker',
  LEGACY_TOPIC: process.env.YATRI_TELEMETRY_TOPIC || 'yatri/sensors',
  COMMAND_TOPIC: process.env.YATRI_COMMAND_TOPIC || 'tracker/command',
  JWT_SECRET: process.env.JWT_SECRET || 'replace-me-in-production',
  JWT_REFRESH_SECRET: process.env.JWT_REFRESH_SECRET || 'replace-me-in-production-refresh',
  JWT_EXPIRES_IN: process.env.JWT_EXPIRES_IN || '15m',
  JWT_REFRESH_EXPIRES_IN: process.env.JWT_REFRESH_EXPIRES_IN || '7d',
  ADMIN_EMAIL: process.env.ADMIN_EMAIL || 'admin@yatri.local',
  ADMIN_PASSWORD: process.env.ADMIN_PASSWORD || 'ChangeMe123!',
  ADMIN_NAME: process.env.ADMIN_NAME || 'System Administrator',
  OFFLINE_AFTER_MS: Number(process.env.YATRI_OFFLINE_AFTER_MS || 45000),
  MAX_HISTORY: Number(process.env.MAX_HISTORY || 300)
};
