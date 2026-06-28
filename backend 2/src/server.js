const express = require('express');
const http = require('http');
const path = require('path');
const cors = require('cors');
const helmet = require('helmet');
const rateLimit = require('express-rate-limit');
const mqtt = require('mqtt');
const { Server } = require('socket.io');
const ExcelJS = require('exceljs');
const PDFDocument = require('pdfkit');
const { connectDatabase, models } = require('./models');
const { hashPassword, comparePassword, issueTokens, verifyAccessToken, verifyRefreshToken } = require('./auth');
const {
  PORT,
  HOST,
  MQTT_URI,
  MQTT_ROOT,
  LEGACY_TOPIC,
  COMMAND_TOPIC,
  ADMIN_EMAIL,
  ADMIN_PASSWORD,
  ADMIN_NAME,
  OFFLINE_AFTER_MS,
  MAX_HISTORY,
  JWT_SECRET
} = require('./config');

const app = express();
const server = http.createServer(app);
const io = new Server(server, { cors: { origin: '*' } });

app.disable('x-powered-by');
app.use(helmet({
  contentSecurityPolicy: {
    directives: {
      defaultSrc: ["'self'"],
      scriptSrc: ["'self'", "'unsafe-inline'", "https://cdnjs.cloudflare.com"],
      styleSrc: ["'self'", "'unsafe-inline'", "https://cdnjs.cloudflare.com"],
      imgSrc: ["'self'", "data:", "https://*.tile.openstreetmap.org", "https://cdnjs.cloudflare.com"],
      connectSrc: ["'self'", "ws:", "wss:"],
      fontSrc: ["'self'", "https://cdnjs.cloudflare.com", "data:"],
      objectSrc: ["'none'"]
    }
  }
}));
app.use(cors({ origin: true, credentials: true }));
app.use(express.json({ limit: '1mb' }));
app.use(rateLimit({ windowMs: 15 * 60 * 1000, max: 300, standardHeaders: true, legacyHeaders: false }));
app.use(express.static(path.join(__dirname, '..')));

const ROLE_RANK = { viewer: 0, operator: 1, admin: 2 };
const RFID_ATTENDANCE_REPEAT_MS = 1200;
const RFID_ATTENDANCE_SIGNATURE_TTL_MS = 10000;
const state = {
  latestData: null,
  history: [],
  alerts: [],
  attendance: [],
  gpsHistory: [],
  motionEvents: [],
  imuHistory: [],
  rfidEvents: [],
  users: [],
  rfidCards: {},
  devices: {},
  logs: [],
  connected: false,
  mongoReady: false,
  mqttReady: false
};

let mqttClient = null;
let mqttTopics = [];
let latestWifiCommand = null;
const recentAttendanceScans = new Map();

function nowIso() {
  return new Date().toISOString();
}

function toNumber(value, fallback = 0) {
  const n = Number(value);
  return Number.isFinite(n) ? n : fallback;
}

function toDate(value) {
  if (!value) return new Date();
  if (typeof value === 'string') {
    const d = new Date(value);
    return Number.isNaN(d.getTime()) ? new Date() : d;
  }
  const n = Number(value);
  if (!Number.isFinite(n)) return new Date();
  return new Date(n < 1000000000000 ? n * 1000 : n);
}

function normalizeUid(value) {
  if (value === undefined || value === null) return null;
  const uid = String(value).trim().replace(/[\s:-]/g, '').toUpperCase();
  return uid || null;
}

function cleanText(value, max = 200) {
  return String(value || '').trim().slice(0, max);
}

function normalizeScanTimestampMs(value) {
  if (value === undefined || value === null || value === '') return null;
  const n = Number(value);
  if (!Number.isFinite(n)) {
    const d = new Date(value);
    return Number.isNaN(d.getTime()) ? null : d.getTime();
  }
  return n < 1000000000000 ? n * 1000 : n;
}

function shouldRecordAttendance(uid, sourceTimestamp, timestampMs = Date.now()) {
  const sourceTimestampMs = normalizeScanTimestampMs(sourceTimestamp);
  const signature = sourceTimestampMs ? `${uid}:${sourceTimestampMs}` : null;
  if (signature && recentAttendanceScans.has(signature)) {
    return false;
  }

  const repeatKey = `last:${uid}`;
  const lastSeenMs = recentAttendanceScans.get(repeatKey) || 0;
  if (!signature && timestampMs - lastSeenMs < RFID_ATTENDANCE_REPEAT_MS) {
    return false;
  }

  if (signature) recentAttendanceScans.set(signature, timestampMs);
  recentAttendanceScans.set(repeatKey, timestampMs);
  if (recentAttendanceScans.size > 500) {
    const cutoff = timestampMs - RFID_ATTENDANCE_SIGNATURE_TTL_MS;
    for (const [entryKey, entryTime] of recentAttendanceScans.entries()) {
      if (!entryKey.startsWith('last:') && entryTime < cutoff) recentAttendanceScans.delete(entryKey);
    }
  }
  return true;
}

function sanitizeUser(user) {
  if (!user) return null;
  if (user.toObject) user = user.toObject();
  const { passwordHash, ...rest } = user;
  return rest;
}

function getStatus() {
  const now = Date.now();
  const lastSeen = state.latestData?.received_at || state.latestData?.timestamp || null;
  const offline = !state.latestData || (lastSeen ? now - new Date(lastSeen).getTime() > OFFLINE_AFTER_MS : true);
  return {
    connected: Boolean(state.latestData) && !offline,
    mqttConnected: state.mqttReady,
    databaseConnected: state.mongoReady,
    vehicleStatus: state.latestData?.vehicle_status || (offline ? 'OFFLINE' : 'UNKNOWN'),
    lastSeen: lastSeen || null,
    lastSeenAgeMs: lastSeen ? now - new Date(lastSeen).getTime() : null,
    gps: state.latestData?.gps || null,
    imu: state.latestData?.imu || null,
    rfid: state.latestData?.rfid || null,
    alerts: state.alerts.slice(0, 10),
    dataPoints: state.history.length,
    deviceCount: Object.keys(state.devices).length
  };
}

function getSnapshot() {
  return {
    status: getStatus(),
    latest: state.latestData,
    history: state.history.slice(0, 50),
    alerts: state.alerts.slice(0, 20),
    attendance: state.attendance.slice(0, 20),
    gpsHistory: state.gpsHistory.slice(0, 50),
    motionEvents: state.motionEvents.slice(0, 20),
    imuHistory: state.imuHistory.slice(0, 120),
    users: state.users.slice(0, 50),
    rfid: Object.values(state.rfidCards || {}).slice(0, 200),
    devices: Object.values(state.devices).slice(0, 50)
  };
}

function pushLog(level, source, message, metadata = {}) {
  const entry = { level, source, message, metadata, createdAt: nowIso() };
  state.logs.unshift(entry);
  if (state.logs.length > 200) state.logs.pop();
  if (state.mongoReady) {
    models.SystemLog.create(entry).catch(() => {});
  }
}

async function bootstrapAdminUser() {
  if (state.mongoReady) {
    const existing = await models.User.findOne({ email: ADMIN_EMAIL });
    if (!existing) {
      const passwordHash = await hashPassword(ADMIN_PASSWORD);
      const admin = await models.User.create({
        email: ADMIN_EMAIL,
        passwordHash,
        name: ADMIN_NAME,
        role: 'admin',
        active: true
      });
      state.users = [sanitizeUser(admin)];
      pushLog('info', 'auth', 'Seeded default admin user');
    } else {
      state.users = [sanitizeUser(existing)];
    }
    return;
  }

  const existing = state.users.find((user) => user.email === ADMIN_EMAIL);
  if (!existing) {
    const passwordHash = await hashPassword(ADMIN_PASSWORD);
    state.users = [{
      id: `local-${Date.now()}`,
      email: ADMIN_EMAIL,
      passwordHash,
      name: ADMIN_NAME,
      role: 'admin',
      active: true
    }];
  }
}

async function loadUsersFromDb() {
  if (!state.mongoReady) return;
  const users = await models.User.find({}).sort({ createdAt: -1 }).lean();
  state.users = users.map(sanitizeUser);
}

async function loadRfidCardsFromDb() {
  if (!state.mongoReady) return;
  const cards = await models.RfidCard.find({}).sort({ lastSeen: -1 }).limit(200).lean();
  cards.forEach((card) => {
    if (card?.uid) {
      state.rfidCards[card.uid] = { ...card, lastSeen: card.lastSeen || card.updatedAt || new Date().toISOString() };
    }
  });
}

function hasRole(user, requiredRole) {
  if (!user) return false;
  return ROLE_RANK[user.role] >= ROLE_RANK[requiredRole];
}

function authMiddleware(requiredRole = 'viewer') {
  return (req, res, next) => {
    const authHeader = req.headers.authorization || '';
    const token = authHeader.startsWith('Bearer ') ? authHeader.slice(7) : null;
    if (!token) {
      return res.status(401).json({ error: 'Authentication required' });
    }

    try {
      const decoded = verifyAccessToken(token);
      req.user = decoded;
      if (!hasRole(decoded, requiredRole)) {
        return res.status(403).json({ error: 'Forbidden' });
      }
      return next();
    } catch (error) {
      return res.status(401).json({ error: 'Invalid or expired token' });
    }
  };
}

function extractRfid(raw) {
  const rfid = raw.rfid || raw.card || raw;
  const uid = normalizeUid(rfid.uid || rfid.card_uid || rfid.cardUid || raw.uid || raw.card_uid || raw.cardUid);
  if (!uid) return null;
  return {
    uid,
    name: cleanText(rfid.name || raw.name || raw.rfid_name || ''),
    known: Boolean(rfid.known || raw.known),
    reader: cleanText(rfid.reader || raw.reader || 'RC522', 50),
    present: Boolean(rfid.present ?? raw.present ?? true),
    sourceTimestamp: rfid.timestamp ?? raw.timestamp ?? null
  };
}

function extractGps(raw) {
  const gps = raw.gps || raw.location || raw;
  return {
    lat: toNumber(gps.lat ?? gps.latitude ?? raw.lat ?? raw.latitude, 0),
    lon: toNumber(gps.lon ?? gps.lng ?? gps.longitude ?? raw.lon ?? raw.lng ?? raw.longitude, 0),
    altitude_m: toNumber(gps.altitude_m ?? gps.altitude ?? raw.altitude_m ?? raw.altitude, 0),
    speed_kmph: toNumber(gps.speed_kmph ?? raw.speed_kmph ?? gps.speed ?? raw.speed, 0),
    satellites: toNumber(gps.satellites ?? raw.satellites, 0),
    fix: Boolean(gps.fix ?? raw.fix ?? gps.fix_quality ?? raw.fix_quality ?? false),
    heading: toNumber(gps.heading ?? raw.heading, 0)
  };
}

function extractImu(raw) {
  const imu = raw.imu || raw;
  const accel = imu.accel || raw.accel || {};
  const gyro = imu.gyro || raw.gyro || {};
  const mag = imu.mag || raw.mag || {};
  return {
    accel_x: toNumber(accel.x ?? imu.accel_x ?? raw.accel_x, 0),
    accel_y: toNumber(accel.y ?? imu.accel_y ?? raw.accel_y, 0),
    accel_z: toNumber(accel.z ?? imu.accel_z ?? raw.accel_z, 0),
    gyro_x: toNumber(gyro.x ?? imu.gyro_x ?? raw.gyro_x, 0),
    gyro_y: toNumber(gyro.y ?? imu.gyro_y ?? raw.gyro_y, 0),
    gyro_z: toNumber(gyro.z ?? imu.gyro_z ?? raw.gyro_z, 0),
    mag_x: toNumber(mag.x ?? imu.mag_x ?? raw.mag_x, 0),
    mag_y: toNumber(mag.y ?? imu.mag_y ?? raw.mag_y, 0),
    mag_z: toNumber(mag.z ?? imu.mag_z ?? raw.mag_z, 0),
    roll: toNumber(imu.roll ?? raw.roll, 0),
    pitch: toNumber(imu.pitch ?? raw.pitch, 0),
    yaw: toNumber(imu.yaw ?? raw.yaw, 0),
    heading: toNumber(imu.heading ?? imu.compass_heading ?? raw.heading ?? raw.compass_heading, 0),
    movement: Boolean(imu.movement ?? raw.movement ?? false)
  };
}

function normalizeTelemetry(payload, topic) {
  const gps = extractGps(payload);
  const imu = extractImu(payload);
  const rfid = extractRfid(payload);
  const eventType = payload.event?.type || payload.event_type || (topic.endsWith('/events') ? 'event' : 'none');
  const timestamp = payload.timestamp || new Date().toISOString();
  return {
    device_id: payload.device_id || payload.device || payload.deviceName || 'tracker-01',
    device_name: payload.device_name || payload.deviceName || 'Tracker',
    vehicle_status: payload.vehicle_status || payload.vehicleStatus || (gps.fix ? 'IDLE' : 'GPS_LOST'),
    gps,
    imu,
    rfid,
    event: {
      active: Boolean(payload.event?.active || payload.event?.type || (topic.endsWith('/events') && eventType !== 'none')),
      type: eventType,
      priority: Boolean(payload.event?.priority || false)
    },
    timestamp,
    received_at: nowIso(),
    network_status: payload.network_status || 'CONNECTED',
    component_status: payload.component_status || payload.componentStatus || {
      gps: gps.fix ? 'ACTIVE' : 'RETRYING',
      imu: imu ? 'ACTIVE' : 'OFF',
      rfid: rfid ? 'ACTIVE' : 'UNKNOWN',
      wifi: 'CONNECTED',
      mqtt_or_cloud: state.mqttReady ? 'CONNECTED' : 'DISCONNECTED'
    }
  };
}

function emitSnapshot() {
  io.emit('snapshot', getSnapshot());
}

function buildLegacyStatusResponse() {
  const status = getStatus();
  return {
    vehicleStatus: status.vehicleStatus || 'UNKNOWN',
    lastSeen: status.lastSeen,
    networkStatus: status.gps ? 'CONNECTED' : 'DISCONNECTED',
    mqttConnected: status.mqttConnected,
    databaseConnected: status.databaseConnected,
    wifiPortal: {
      ssid: null,
      passwordSet: false,
      commandTopic: COMMAND_TOPIC,
      latestCommand: latestWifiCommand
    }
  };
}

function buildLegacyLatestResponse() {
  const latest = state.latestData || {};
  return {
    ...latest,
    gps: latest.gps || null,
    imu: latest.imu || null,
    component_status: latest.component_status || {},
    bus_id: latest.bus_id || null,
    vehicle_status: latest.vehicle_status || getStatus().vehicleStatus || 'UNKNOWN',
    last_seen_iso: latest.last_seen_iso || latest.received_at || null,
    speed_kmph: latest.speed_kmph ?? latest.gps?.speed_kmph ?? null,
    heading: latest.heading ?? latest.gps?.heading ?? null,
    gps_valid: latest.gps_valid ?? Boolean(latest.gps && (latest.gps.lat || latest.gps.lon)),
    network_status: latest.network_status || 'DISCONNECTED'
  };
}

function buildLegacyRfidResponse() {
  const latest = state.latestData?.rfid || null;
  const cards = Object.values(state.rfidCards || {}).map((card) => ({
    uid: card.uid,
    name: card.name || card.fullName || 'Unassigned',
    fullName: card.fullName || card.name || '',
    department: card.department || '',
    lastSeen: card.lastSeen || card.updatedAt || null,
    updatedAt: card.lastSeen || card.updatedAt || null
  }));
  return { latest, cards };
}

function buildLegacyWifiResponse() {
  return {
    ssid: null,
    passwordSet: false,
    commandTopic: COMMAND_TOPIC,
    latestCommand: latestWifiCommand
  };
}

function emitNotification(title, message, payload = {}) {
  io.emit('notification', { title, message, payload, timestamp: nowIso() });
}

async function upsertRfidCard(cardData) {
  const uid = normalizeUid(cardData.uid);
  if (!uid) return null;
  const payload = {
    uid,
    name: cleanText(cardData.name || cardData.fullName || '', 120),
    fullName: cleanText(cardData.fullName || cardData.name || '', 120),
    studentId: cleanText(cardData.studentId || '', 50),
    busNo: cleanText(cardData.busNo || cardData.route || '', 40),
    employeeId: cleanText(cardData.employeeId || '', 50),
    department: cleanText(cardData.department || '', 80),
    phone: cleanText(cardData.phone || '', 40),
    notes: cleanText(cardData.notes || '', 500),
    active: cardData.active !== false,
    ignored: Boolean(cardData.ignored)
  };

  const now = new Date().toISOString();
  state.rfidCards[uid] = { ...payload, lastSeen: now, updatedAt: now };
  if (state.mongoReady) {
    const saved = await models.RfidCard.findOneAndUpdate({ uid }, { $set: payload }, { upsert: true, new: true, setDefaultsOnInsert: true });
    return saved.toObject();
  }
  return payload;
}

async function registerRfidScan(item, context = {}) {
  const uid = normalizeUid(item.uid);
  if (!uid) return null;
  let existingCard = state.rfidCards[uid] || null;
  const name = existingCard?.name || item.name || 'Unassigned';
  const attendanceId = `att-${Date.now()}-${Math.floor(Math.random()*10000)}`;
  const record = {
    uid,
    name,
    device_id: context.device_id || state.latestData?.device_id || 'unknown',
    device_name: context.device_name || state.latestData?.device_name || 'Tracker',
    timestamp: new Date().toISOString(),
    latitude: context.gps?.lat ?? state.latestData?.gps?.lat ?? null,
    longitude: context.gps?.lon ?? state.latestData?.gps?.lon ?? null,
    altitude_m: context.gps?.altitude_m ?? state.latestData?.gps?.altitude_m ?? null,
    known: Boolean(existingCard || item.known),
    gps: context.gps || state.latestData?.gps || null
  };
  state.rfidEvents.unshift(record);
  if (state.rfidEvents.length > 100) state.rfidEvents.pop();
  if (state.mongoReady) {
    await models.RfidEvent.create({ ...record, raw: context.raw || {} });
  }

  // If mongo is enabled, try to fetch card from DB when in-memory record is not available
  if (!existingCard && state.mongoReady) {
    try {
      const dbCard = await models.RfidCard.findOne({ uid }).lean();
      if (dbCard) {
        existingCard = dbCard;
        state.rfidCards[uid] = { ...(state.rfidCards[uid] || {}), ...dbCard };
      }
    } catch (e) {
      // ignore DB lookup errors and proceed
    }
  }

  if (existingCard) {
    const attendanceName = existingCard.name || existingCard.fullName || name;
    state.rfidCards[uid] = {
      ...(state.rfidCards[uid] || {}),
      uid,
      name: attendanceName,
      fullName: existingCard.fullName || attendanceName,
      department: existingCard.department || '',
      lastSeen: record.timestamp,
      updatedAt: record.timestamp
    };

    const scannedAtMs = new Date(record.timestamp).getTime();
    if (!shouldRecordAttendance(uid, item.sourceTimestamp, scannedAtMs)) {
      return record;
    }

    const attendanceEntry = {
      id: attendanceId,
      uid,
      name: attendanceName,
      device_id: record.device_id,
      device_name: record.device_name,
      timestamp: record.timestamp,
      latitude: record.latitude,
      longitude: record.longitude,
      altitude_m: record.altitude_m,
      department: existingCard.department || '',
      studentId: existingCard.studentId || '',
      busNo: existingCard.busNo || ''
    };
    state.attendance.unshift(attendanceEntry);
    if (state.attendance.length > 200) state.attendance.pop();
    if (state.mongoReady) {
      await models.Attendance.create({
        id: attendanceId,
        uid,
        name: attendanceName,
        device_id: record.device_id,
        device_name: record.device_name,
        department: existingCard.department || '',
        studentId: existingCard.studentId || '',
        busNo: existingCard.busNo || '',
        timestamp: record.timestamp,
        latitude: record.latitude,
        longitude: record.longitude,
        altitude_m: record.altitude_m,
        raw: { known: true }
      });
    }
    emitNotification('Attendance Recorded', `${attendanceName} checked in`, { uid });
    io.emit('attendance', { uid, name: attendanceName, timestamp: record.timestamp });
  } else {
    emitNotification('New RFID Detected', `Card ${uid} needs registration`, { uid });
    io.emit('rfid-detected', { uid, timestamp: record.timestamp });
  }
  return record;
}

async function persistDeviceSnapshot(normalized) {
  if (!state.mongoReady) {
    state.devices[normalized.device_id] = {
      device_id: normalized.device_id,
      device_name: normalized.device_name,
      firmware_version: normalized.firmware_version || 'unknown',
      vehicle_status: normalized.vehicle_status,
      network_status: normalized.network_status,
      component_status: normalized.component_status,
      last_seen_at: normalized.received_at,
      last_payload: normalized
    };
    return;
  }

  await models.Device.findOneAndUpdate({ device_id: normalized.device_id }, {
    $set: {
      device_id: normalized.device_id,
      device_name: normalized.device_name,
      vehicle_status: normalized.vehicle_status,
      network_status: normalized.network_status,
      component_status: normalized.component_status,
      last_seen_at: new Date(normalized.received_at),
      last_payload: normalized
    },
    $setOnInsert: {
      firmware_version: normalized.firmware_version || 'unknown'
    }
  }, { upsert: true, new: true });
}

async function handleTelemetry(topic, payload) {
  const normalized = normalizeTelemetry(payload, topic);
  state.latestData = normalized;
  state.history.unshift(normalized);
  if (state.history.length > MAX_HISTORY) state.history.pop();

  if (normalized.gps && (normalized.gps.lat || normalized.gps.lon)) {
    state.gpsHistory.unshift({ device_id: normalized.device_id, timestamp: normalized.received_at, gps: normalized.gps, raw: payload });
    if (state.gpsHistory.length > 200) state.gpsHistory.pop();
  }

  if (normalized.imu) {
    state.imuHistory.unshift({
      device_id: normalized.device_id,
      timestamp: normalized.received_at,
      accel_x: normalized.imu.accel_x,
      accel_y: normalized.imu.accel_y,
      accel_z: normalized.imu.accel_z,
      gyro_x: normalized.imu.gyro_x,
      gyro_y: normalized.imu.gyro_y,
      gyro_z: normalized.imu.gyro_z,
      heading: normalized.imu.heading
    });
    if (state.imuHistory.length > 120) state.imuHistory.pop();
  }

  if (normalized.imu?.movement || normalized.event.active) {
    const eventType = normalized.event.active ? normalized.event.type : 'motion';
    const eventDoc = {
      device_id: normalized.device_id,
      timestamp: normalized.received_at,
      event_type: eventType,
      imu: normalized.imu,
      raw: payload
    };
    state.motionEvents.unshift(eventDoc);
    if (state.motionEvents.length > 100) state.motionEvents.pop();
    state.alerts.unshift({
      type: eventType,
      device_id: normalized.device_id,
      timestamp: normalized.received_at,
      gps: normalized.gps,
      imu: normalized.imu
    });
    if (state.alerts.length > 100) state.alerts.pop();
    emitNotification(eventType.toUpperCase(), `${eventType} detected`, { device_id: normalized.device_id });
    if (state.mongoReady) {
      await models.MotionEvent.create(eventDoc);
    }
  }

  if (normalized.rfid) {
    const scan = await registerRfidScan(normalized.rfid, {
      device_id: normalized.device_id,
      device_name: normalized.device_name,
      gps: normalized.gps,
      raw: payload
    });
    normalized.rfid = scan;
  }

  await Promise.allSettled([
    persistDeviceSnapshot(normalized),
    (state.mongoReady ? models.GpsPoint.create({ device_id: normalized.device_id, timestamp: normalized.received_at, gps: normalized.gps, raw: payload }) : Promise.resolve())
  ]);

  emitSnapshot();
  io.emit('telemetry', normalized);
  pushLog('info', 'telemetry', `${topic} ${normalized.device_id}`);
}

function publishCommand(command) {
  if (mqttClient && mqttClient.connected) {
    mqttClient.publish(COMMAND_TOPIC, JSON.stringify(command), { qos: 1 });
  }
}

function connectMqtt() {
  console.log(`[MQTT] Connecting to ${MQTT_URI}...`);
  mqttClient = mqtt.connect(MQTT_URI, { 
    reconnectPeriod: 5000,
    connectTimeout: 10000,
    keepalive: 60
  });
  
  mqttClient.on('connect', () => {
    state.mqttReady = true;
    mqttTopics = [LEGACY_TOPIC, `${MQTT_ROOT}/#`];
    console.log(`[MQTT] ✓ Connected! Subscribing to: ${mqttTopics.join(', ')}`);
    
    mqttClient.subscribe(mqttTopics, (error) => {
      if (error) {
        console.error(`[MQTT] ✗ Subscription failed:`, error);
        pushLog('error', 'mqtt', `Subscription failed: ${error.message}`);
        return;
      }
      console.log(`[MQTT] ✓ Subscribed to ${mqttTopics.length} topic(s)`);
      pushLog('info', 'mqtt', `Subscribed to ${mqttTopics.join(', ')}`);
      emitNotification('MQTT Connected', 'Live telemetry channel is active', {});
      io.emit('mqtt-status', { connected: true });
    });
  });

  mqttClient.on('message', (topic, message) => {
    try {
      const raw = JSON.parse(message.toString());
      console.log(`[MQTT] 📨 Received on ${topic}:`, JSON.stringify(raw).substring(0, 100) + '...');
      handleTelemetry(topic, raw).catch((error) => {
        console.error(`[MQTT] ✗ Telemetry error:`, error);
        pushLog('error', 'telemetry', error.message);
      });
    } catch (error) {
      console.error(`[MQTT] ✗ Invalid JSON on ${topic}:`, error.message);
      pushLog('error', 'telemetry', `Invalid payload on ${topic}: ${error.message}`);
    }
  });

  mqttClient.on('close', () => {
    state.mqttReady = false;
    console.log(`[MQTT] ✗ Connection closed`);
    io.emit('mqtt-status', { connected: false });
  });

  mqttClient.on('error', (error) => {
    state.mqttReady = false;
    console.error(`[MQTT] ✗ Error:`, error.message);
    pushLog('error', 'mqtt', error.message);
    io.emit('mqtt-status', { connected: false, error: error.message });
  });

  mqttClient.on('reconnect', () => {
    console.log(`[MQTT] 🔄 Attempting to reconnect...`);
  });
}

app.get('/api/health', (req, res) => res.json({ status: 'ok', timestamp: new Date().toISOString() }));
app.get('/api/latest', (req, res) => res.json(buildLegacyLatestResponse()));
app.get('/api/status', (req, res) => res.json(buildLegacyStatusResponse()));
app.get('/api/history', (req, res) => res.json(state.history.slice(0, 100)));
app.get('/api/alerts', (req, res) => res.json(state.alerts.slice(0, 50)));
app.get('/api/rfid', (req, res) => res.json(buildLegacyRfidResponse()));
app.post('/api/rfid', async (req, res) => {
  const card = await upsertRfidCard(req.body);
  if (card) {
    state.latestData = {
      ...(state.latestData || {}),
      rfid: {
        uid: card.uid,
        name: card.name || card.fullName || 'Unassigned',
        known: true,
        present: true
      }
    };
  }
  res.json(buildLegacyRfidResponse());
});
app.get('/api/wifi', (req, res) => res.json(buildLegacyWifiResponse()));

app.get('/api/diagnostics', (req, res) => {
  res.json({
    backend: {
      version: '1.0.0',
      uptime: Math.floor(process.uptime()),
      memory: process.memoryUsage(),
      timestamp: new Date().toISOString()
    },
    mqtt: {
      connected: state.mqttReady,
      broker: MQTT_URI,
      topics: { legacy: LEGACY_TOPIC, root: MQTT_ROOT },
      lastMessage: state.latestData ? { device_id: state.latestData.device_id, at: state.latestData.received_at } : null
    },
    database: {
      connected: state.mongoReady,
      uri: MONGODB_URI ? '***configured***' : 'not configured',
      type: state.mongoReady ? 'MongoDB' : 'In-Memory'
    },
    data: {
      devices: Object.keys(state.devices).length,
      history: state.history.length,
      alerts: state.alerts.length,
      users: state.users.length,
      rfidCards: Object.keys(state.rfidCards).length,
      attendance: state.attendance.length
    },
    recentLogs: state.logs.slice(0, 20)
  });
});

// Development helper: simulate an RFID scan (calls registerRfidScan)
app.post('/api/devtools/rfid-simulate', async (req, res) => {
  const body = req.body || {};
  try {
    const record = await registerRfidScan(body, { raw: body });
    // return latest snapshot and the created record
    res.json({ ok: true, record, snapshot: getSnapshot() });
  } catch (err) {
    res.status(500).json({ error: String(err) });
  }
});

app.get('/api/auth/me', authMiddleware('viewer'), (req, res) => res.json({ user: req.user }));

app.post('/api/auth/login', async (req, res) => {
  const { email, password } = req.body || {};
  if (!email || !password) {
    return res.status(400).json({ error: 'Email and password are required' });
  }

  const user = await (async () => {
    if (state.mongoReady) {
      const dbUser = await models.User.findOne({ email }).lean();
      return dbUser;
    }
    return state.users.find((entry) => entry.email === email);
  })();

  if (!user || !(await comparePassword(password, user.passwordHash))) {
    pushLog('warn', 'auth', `Failed login attempt for ${email}`);
    return res.status(401).json({ error: 'Invalid credentials' });
  }

  if (!user.active) {
    return res.status(403).json({ error: 'User is disabled' });
  }

  const tokens = issueTokens(user);
  if (state.mongoReady) {
    await models.User.findByIdAndUpdate(user._id, { lastLoginAt: new Date() });
  }
  pushLog('info', 'auth', `User ${email} logged in`);
  res.json({ user: sanitizeUser(user), ...tokens });
});

app.post('/api/auth/refresh', (req, res) => {
  const { refreshToken } = req.body || {};
  if (!refreshToken) return res.status(400).json({ error: 'Refresh token required' });

  try {
    const payload = verifyRefreshToken(refreshToken);
    const user = state.mongoReady
      ? (state.users.find((entry) => entry.email === payload.email) || null)
      : state.users.find((entry) => entry.email === payload.email);
    if (!user) return res.status(401).json({ error: 'Invalid refresh token' });
    const tokens = issueTokens(user);
    res.json(tokens);
  } catch (error) {
    res.status(401).json({ error: 'Invalid refresh token' });
  }
});

app.post('/api/auth/logout', authMiddleware('viewer'), (req, res) => {
  res.json({ ok: true });
});

app.get('/api/dashboard/summary', (req, res) => res.json(getSnapshot()));
app.get('/api/status', (req, res) => res.json(getStatus()));
app.get('/api/alerts', (req, res) => res.json(state.alerts.slice(0, 50)));
app.get('/api/history', (req, res) => res.json(state.history.slice(0, 100)));

app.get('/api/devices', async (req, res) => {
  if (state.mongoReady) {
    const devices = await models.Device.find({}).sort({ last_seen_at: -1 }).lean();
    res.json(devices);
    return;
  }
  res.json(Object.values(state.devices));
});

app.post('/api/devices/:deviceId/restart', (req, res) => {
  publishCommand({ type: 'restart_device', device_id: req.params.deviceId, timestamp: nowIso() });
  res.json({ ok: true, deviceId: req.params.deviceId });
});

app.post('/api/devices/:deviceId/reset-wifi', (req, res) => {
  publishCommand({ type: 'reset_wifi', device_id: req.params.deviceId, timestamp: nowIso() });
  res.json({ ok: true, deviceId: req.params.deviceId });
});

app.get('/api/gps/current', (req, res) => res.json(state.latestData?.gps || null));
app.get('/api/gps/history', async (req, res) => {
  const deviceId = req.query.deviceId;
  if (state.mongoReady) {
    const query = deviceId ? { device_id: deviceId } : {};
    const rows = await models.GpsPoint.find(query).sort({ timestamp: -1 }).limit(200).lean();
    res.json(rows);
    return;
  }
  res.json(state.gpsHistory.filter((entry) => !deviceId || entry.device_id === deviceId));
});

app.get('/api/attendance', async (req, res) => {
  const { from, to, user, department, deviceId } = req.query;
  const query = {};
  if (from || to) {
    query.timestamp = {};
    if (from) query.timestamp.$gte = new Date(from);
    if (to) query.timestamp.$lte = new Date(to);
  }
  if (user) query.name = new RegExp(user, 'i');
  if (department) query.department = new RegExp(department, 'i');
  if (deviceId) query.device_id = deviceId;

  if (state.mongoReady) {
    const rows = await models.Attendance.find(query).sort({ timestamp: -1 }).limit(200).lean();
    res.json(rows.map((row) => ({ ...row, id: String(row._id || row.id || row.attendanceId || '') })));
    return;
  }
  res.json(state.attendance.filter((entry) => (!from || new Date(entry.timestamp) >= new Date(from)) && (!to || new Date(entry.timestamp) <= new Date(to)) && (!user || entry.name.toLowerCase().includes(String(user).toLowerCase())) && (!department || (entry.department || '').toLowerCase().includes(String(department).toLowerCase())) && (!deviceId || entry.device_id === deviceId)).map((entry) => ({
    ...entry,
    id: String(entry.id || entry._id || entry.attendanceId || `${entry.uid || 'unknown'}-${entry.timestamp || Date.now()}`)
  })));
});

// Delete single attendance record by id
app.delete('/api/attendance/:id', async (req, res) => {
  const id = String(req.params.id || '').trim();
  if (!id) return res.status(400).json({ error: 'Attendance id required' });
  const before = state.attendance.length;
  state.attendance = state.attendance.filter((entry) => String(entry.id || entry._id || entry.attendanceId || '') !== id);
  const after = state.attendance.length;
  if (state.mongoReady) {
    await models.Attendance.deleteOne({ $or: [{ id }, { attendanceId: id }, { _id: id }] }).catch(() => {});
  }
  res.json({ ok: true, removed: before - after });
});

app.get('/api/attendance/export', async (req, res) => {
  const format = (req.query.format || 'csv').toLowerCase();
  const records = state.mongoReady
    ? await models.Attendance.find({}).sort({ timestamp: -1 }).limit(500).lean()
    : state.attendance.slice(0, 200);
  const rows = records.map((record) => ({
    name: record.name || '',
    uid: record.uid || '',
    date: record.timestamp ? new Date(record.timestamp).toISOString().slice(0, 10) : '',
    time: record.timestamp ? new Date(record.timestamp).toISOString().slice(11, 19) : '',
    latitude: record.latitude ?? '',
    longitude: record.longitude ?? '',
    altitude: record.altitude_m ?? '',
    device: record.device_name || record.device_id || ''
  }));

  if (format === 'csv') {
    const lines = [
      'name,uid,date,time,latitude,longitude,altitude,device',
      ...rows.map((row) => Object.values(row).map((value) => `"${String(value).replace(/"/g, '""')}"`).join(','))
    ];
    res.setHeader('Content-Type', 'text/csv; charset=utf-8');
    res.setHeader('Content-Disposition', 'attachment; filename="attendance.csv"');
    res.send(lines.join('\n'));
    return;
  }

  if (format === 'excel') {
    const workbook = new ExcelJS.Workbook();
    const sheet = workbook.addWorksheet('Attendance');
    sheet.columns = [
      { header: 'Name', key: 'name', width: 24 },
      { header: 'UID', key: 'uid', width: 18 },
      { header: 'Date', key: 'date', width: 12 },
      { header: 'Time', key: 'time', width: 10 },
      { header: 'Latitude', key: 'latitude', width: 14 },
      { header: 'Longitude', key: 'longitude', width: 14 },
      { header: 'Altitude', key: 'altitude', width: 12 },
      { header: 'Device', key: 'device', width: 24 }
    ];
    sheet.addRows(rows);
    res.setHeader('Content-Type', 'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet');
    res.setHeader('Content-Disposition', 'attachment; filename="attendance.xlsx"');
    await workbook.xlsx.write(res);
    res.end();
    return;
  }

  const doc = new PDFDocument();
  res.setHeader('Content-Type', 'application/pdf');
  res.setHeader('Content-Disposition', 'attachment; filename="attendance.pdf"');
  doc.pipe(res);
  doc.fontSize(16).text('Attendance Report', { underline: true });
  doc.moveDown();
  rows.slice(0, 40).forEach((row) => {
    doc.fontSize(10).text(`${row.date} ${row.time} | ${row.name} | ${row.uid} | ${row.device}`);
  });
  doc.end();
});

app.get('/api/rfid/users', async (req, res) => {
  if (state.mongoReady) {
    const cards = await models.RfidCard.find({}).sort({ lastSeen: -1 }).limit(200).lean();
    res.json(cards);
    return;
  }
  res.json(Object.values(state.rfidCards));
});

app.post('/api/rfid/users', async (req, res) => {
  const card = await upsertRfidCard(req.body);
  res.json(card);
});

app.put('/api/rfid/users/:uid', async (req, res) => {
  const card = await upsertRfidCard({ uid: req.params.uid, ...req.body });
  res.json(card);
});

app.delete('/api/rfid/users/:uid', async (req, res) => {
  const uid = normalizeUid(req.params.uid);
  delete state.rfidCards[uid];
  if (state.mongoReady) {
    await models.RfidCard.deleteOne({ uid });
  }
  res.json({ ok: true, uid });
});

app.get('/api/motion/events', async (req, res) => {
  if (state.mongoReady) {
    const events = await models.MotionEvent.find({}).sort({ timestamp: -1 }).limit(200).lean();
    res.json(events);
    return;
  }
  res.json(state.motionEvents.slice(0, 100));
});

app.get('/api/events', (req, res) => res.json(state.alerts.slice(0, 100)));
app.get('/api/system/logs', (req, res) => res.json(state.logs.slice(0, 100)));
app.post('/api/wifi', (req, res) => {
  const { ssid, password } = req.body || {};
  if (!ssid || !password) return res.status(400).json({ error: 'SSID and password are required' });
  const command = { type: 'wifi_config', ssid, password, save: true, restart: true, timestamp: nowIso() };
  latestWifiCommand = { ...command, published: Boolean(mqttClient && mqttClient.connected) };
  publishCommand(command);
  res.json(buildLegacyWifiResponse());
});

app.get('/', (req, res) => {
  res.set('Cache-Control', 'no-store, no-cache, must-revalidate, proxy-revalidate');
  res.set('Pragma', 'no-cache');
  res.set('Expires', '0');
  res.sendFile(path.join(__dirname, '..', 'dashboard.html'));
});

io.on('connection', (socket) => {
  socket.emit('snapshot', getSnapshot());
  socket.on('join-room', (room) => socket.join(room));
});

async function bootstrap() {
  console.log('🚀 YATRI Backend Starting...');
  
  state.mongoReady = await connectDatabase();
  console.log(`📊 Database: ${state.mongoReady ? '✓ MongoDB' : '✓ In-Memory (no persistence)'}`);
  
  await bootstrapAdminUser();
  console.log(`👤 Auth: ${state.users.length} user(s) configured`);
  
  await loadUsersFromDb();
  await loadRfidCardsFromDb();
  console.log(`📝 Configuration: MQTT=${MQTT_URI}, Topics=[${LEGACY_TOPIC}, ${MQTT_ROOT}/#]`);
  
  connectMqtt();
  console.log(`🔗 MQTT: Connecting...`);
  
  server.listen(PORT, HOST, () => {
    console.log(`\n✅ YATRI Backend Ready!`);
    console.log(`   🌐 Dashboard: http://localhost:${PORT}`);
    console.log(`   📊 Diagnostics: http://localhost:${PORT}/api/diagnostics`);
    console.log(`   📡 MQTT: ${MQTT_URI}\n`);
  });
}

bootstrap().catch((error) => {
  console.error(error);
  process.exit(1);
});
