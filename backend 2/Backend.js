const express = require('express');
const mqtt = require('mqtt');
const cors = require('cors');
const fs = require('fs');
const path = require('path');
const mongoose = require('mongoose');

const app = express();
app.use(cors());
app.use(express.json({ limit: '1mb' }));
app.use(express.static(__dirname));

const BROKER = process.env.YATRI_MQTT_URI || process.env.MQTT_BROKER_URI || 'mqtt://broker.hivemq.com:1883';
const LEGACY_TOPIC = process.env.YATRI_TELEMETRY_TOPIC || 'yatri/sensors';
const COMMAND_TOPIC = process.env.YATRI_COMMAND_TOPIC || 'yatri/command';
const TRACKER_ROOT = process.env.YATRI_TRACKER_ROOT || 'tracker';
const OFFLINE_AFTER_MS = Number(process.env.YATRI_OFFLINE_AFTER_MS || 45000);
const PORT = Number(process.env.PORT || 3000);
const MONGODB_URI = process.env.MONGODB_URI || process.env.YATRI_MONGODB_URI || '';
const DATA_DIR = process.env.YATRI_DATA_DIR || __dirname;
const RFID_STORE_FILE = process.env.YATRI_RFID_STORE || path.join(DATA_DIR, 'rfid-cards.json');
const WIFI_STORE_FILE = process.env.YATRI_WIFI_STORE || path.join(DATA_DIR, 'wifi-config.json');
const DASHBOARD_FILE = path.join(__dirname, 'dashboard.html');

let latestData = null;
let dataHistory = [];
let eventAlerts = [];
let cloudConnected = false;
let databaseConnected = false;
let lastValidGps = null;
let latestRfidScan = null;
let rfidScans = [];
let rfidCards = loadJsonFile(RFID_STORE_FILE, {});
let wifiConfig = loadJsonFile(WIFI_STORE_FILE, { ssid: '', password: '' });
let latestWifiCommand = null;

const commonOptions = { timestamps: true, versionKey: false };
const schemas = {
  Device: new mongoose.Schema({
    device_id: { type: String, unique: true, index: true },
    device_name: String,
    bus_id: String,
    firmware_version: String,
    vehicle_status: String,
    network_status: String,
    component_status: Object,
    last_seen_at: Date,
    last_payload: Object
  }, commonOptions),
  User: new mongoose.Schema({
    fullName: String,
    studentId: String,
    employeeId: String,
    department: String,
    phone: String,
    notes: String,
    active: { type: Boolean, default: true }
  }, commonOptions),
  RfidCard: new mongoose.Schema({
    uid: { type: String, unique: true, index: true },
    userId: mongoose.Schema.Types.ObjectId,
    name: String,
    fullName: String,
    studentId: String,
    employeeId: String,
    department: String,
    phone: String,
    notes: String,
    firstSeen: Date,
    lastSeen: Date,
    scanCount: { type: Number, default: 0 },
    ignored: { type: Boolean, default: false }
  }, commonOptions),
  Attendance: new mongoose.Schema({
    uid: { type: String, index: true },
    name: String,
    device_id: String,
    device_name: String,
    bus_id: String,
    trip_id: String,
    timestamp: Date,
    gps: Object,
    altitude_m: Number,
    raw: Object
  }, commonOptions),
  GpsPoint: new mongoose.Schema({
    device_id: String,
    bus_id: String,
    trip_id: String,
    timestamp: Date,
    gps: Object,
    raw: Object
  }, commonOptions),
  MotionSample: new mongoose.Schema({
    device_id: String,
    timestamp: Date,
    imu: Object,
    raw: Object
  }, commonOptions),
  DeviceEvent: new mongoose.Schema({
    device_id: String,
    bus_id: String,
    type: String,
    priority: Boolean,
    timestamp: Date,
    gps: Object,
    speed_kmph: Number,
    raw: Object
  }, commonOptions)
};

const models = Object.fromEntries(
  Object.entries(schemas).map(([name, schema]) => [name, mongoose.model(name, schema)])
);

function loadJsonFile(file, fallback) {
  try {
    if (!fs.existsSync(file)) return fallback;
    const parsed = JSON.parse(fs.readFileSync(file, 'utf8'));
    return parsed && typeof parsed === 'object' ? parsed : fallback;
  } catch (err) {
    console.error(`${path.basename(file)} could not be read:`, err.message);
    return fallback;
  }
}

function saveJsonFile(file, value) {
  try {
    fs.writeFileSync(file, JSON.stringify(value, null, 2));
  } catch (err) {
    console.error(`${path.basename(file)} could not be saved:`, err.message);
  }
}

async function connectDatabase() {
  if (!MONGODB_URI) {
    console.log('MongoDB disabled: set MONGODB_URI to enable durable persistence.');
    return;
  }
  try {
    await mongoose.connect(MONGODB_URI, {
      serverSelectionTimeoutMS: 5000
    });
    databaseConnected = true;
    console.log('MongoDB connected');
  } catch (err) {
    databaseConnected = false;
    console.error('MongoDB unavailable, using local fallback:', err.message);
  }
}

function toNumber(value, fallback = 0) {
  const numeric = Number(value);
  return Number.isFinite(numeric) ? numeric : fallback;
}

function toDate(value) {
  if (!value) return new Date();
  if (typeof value === 'string') {
    const date = new Date(value);
    return Number.isNaN(date.getTime()) ? new Date() : date;
  }
  const numeric = Number(value);
  if (!Number.isFinite(numeric)) return new Date();
  return new Date(numeric < 1000000000000 ? numeric * 1000 : numeric);
}

function normalizeCardUid(value) {
  if (value === undefined || value === null) return null;
  const uid = String(value).trim().replace(/[\s:-]/g, '').toUpperCase();
  return uid || null;
}

function cleanText(value, max = 120) {
  return String(value || '').trim().slice(0, max);
}

function cardFromBody(body, uidValue) {
  const uid = normalizeCardUid(uidValue ?? body.uid);
  if (!uid) return null;
  const fullName = cleanText(body.fullName ?? body.full_name ?? body.name, 120);
  return {
    uid,
    name: fullName,
    fullName,
    studentId: cleanText(body.studentId ?? body.student_id, 50),
    employeeId: cleanText(body.employeeId ?? body.employee_id, 50),
    department: cleanText(body.department, 80),
    phone: cleanText(body.phone, 40),
    notes: cleanText(body.notes, 500),
    ignored: Boolean(body.ignored)
  };
}

function wifiSnapshot() {
  return {
    ssid: wifiConfig.ssid || null,
    passwordSet: Boolean(wifiConfig.password),
    commandTopic: COMMAND_TOPIC,
    latestCommand: latestWifiCommand
      ? { ...latestWifiCommand, password: undefined }
      : null
  };
}

function saveAndPublishWifiConfig(ssidValue, passwordValue) {
  const ssid = cleanText(ssidValue, 32);
  const password = String(passwordValue || '').slice(0, 64);
  if (!ssid || password.length < 8) return null;

  wifiConfig = { ssid, password };
  saveJsonFile(WIFI_STORE_FILE, wifiConfig);

  const command = {
    type: 'wifi_config',
    ssid,
    password,
    save: true,
    restart: true,
    command_id: `wifi-${Date.now()}`,
    timestamp: new Date().toISOString()
  };

  latestWifiCommand = {
    ...command,
    password: undefined,
    published: cloudConnected,
    topic: COMMAND_TOPIC
  };

  client.publish(COMMAND_TOPIC, JSON.stringify(command), { qos: 1 }, (err) => {
    latestWifiCommand = {
      ...latestWifiCommand,
      published: !err,
      error: err ? err.message : undefined,
      publishedAt: err ? undefined : new Date().toISOString()
    };
  });

  return wifiSnapshot();
}

function gpsFromPayload(raw) {
  const gps = raw.gps || raw.location || raw;
  return {
    lat: toNumber(gps.lat ?? gps.latitude, 0),
    lon: toNumber(gps.lon ?? gps.lng ?? gps.longitude, 0),
    altitude_m: toNumber(gps.altitude_m ?? gps.altitude, null),
    speed_kmph: toNumber(gps.speed_kmph ?? raw.speed_kmph, 0),
    heading: toNumber(gps.heading ?? raw.heading, 0),
    satellites: toNumber(gps.satellites, null),
    fix_quality: toNumber(gps.fix_quality, null)
  };
}

function imuFromPayload(raw) {
  const imu = raw.imu || raw;
  const accel = imu.accel || raw.accel || {};
  const gyro = imu.gyro || raw.gyro || {};
  const mag = imu.mag || raw.mag || {};
  return {
    accel: {
      x: toNumber(accel.x ?? imu.accel_x ?? raw.accel_x),
      y: toNumber(accel.y ?? imu.accel_y ?? raw.accel_y),
      z: toNumber(accel.z ?? imu.accel_z ?? raw.accel_z)
    },
    gyro: {
      x: toNumber(gyro.x ?? imu.gyro_x ?? raw.gyro_x),
      y: toNumber(gyro.y ?? imu.gyro_y ?? raw.gyro_y),
      z: toNumber(gyro.z ?? imu.gyro_z ?? raw.gyro_z)
    },
    mag: {
      x: toNumber(mag.x ?? imu.mag_x ?? raw.mag_x),
      y: toNumber(mag.y ?? imu.mag_y ?? raw.mag_y),
      z: toNumber(mag.z ?? imu.mag_z ?? raw.mag_z)
    },
    roll: toNumber(imu.roll ?? raw.roll),
    pitch: toNumber(imu.pitch ?? raw.pitch),
    yaw: toNumber(imu.yaw ?? raw.yaw),
    compass_heading: toNumber(imu.compass_heading ?? raw.compass_heading),
    movement: Boolean(imu.movement ?? raw.movement)
  };
}

function extractRfidPayload(raw) {
  const rfid = raw.rfid || raw.card || raw;
  const uid = normalizeCardUid(
    rfid.uid ?? rfid.card_uid ?? rfid.cardUid ?? raw.rfid_uid ?? raw.rfidUid ?? raw.card_uid ?? raw.cardUid
  );
  if (!uid) return null;
  return {
    uid,
    reader: rfid.reader || raw.rfid_reader || 'RC522',
    present: Boolean(rfid.present ?? raw.rfid_present ?? true),
    known: Boolean(rfid.known ?? raw.known),
    name: rfid.name || raw.name || raw.rfid_name || null
  };
}

function normalizeTelemetry(raw, topic = LEGACY_TOPIC) {
  const now = Date.now();
  const gps = gpsFromPayload(raw);
  const imu = imuFromPayload(raw);
  const componentStatus = raw.component_status || raw.componentStatus || raw.components || {};
  const event = raw.event || (topic.endsWith('/events') ? raw : {});
  const rfid = extractRfidPayload(raw);
  const timestampDate = toDate(raw.timestamp);
  const timestampValue = Math.floor(timestampDate.getTime() / 1000);
  const hasUsableCoordinate = gps.lat !== 0 || gps.lon !== 0;
  const gpsValid = Boolean(raw.gps_valid ?? raw.gpsValid ?? raw.valid ?? hasUsableCoordinate);
  const displayGps = gpsValid && hasUsableCoordinate
    ? gps
    : (lastValidGps ? { ...lastValidGps, speed_kmph: 0 } : gps);

  if (gpsValid && hasUsableCoordinate) {
    lastValidGps = { ...gps };
  }

  const hasImuData = Boolean(raw.imu || raw.accel || raw.gyro || topic.endsWith('/mpu9250'));
  const vehicleStatus = raw.vehicle_status || raw.vehicleStatus || latestData?.vehicle_status || (gpsValid ? 'IDLE' : 'GPS_LOST');

  return {
    ...raw,
    topic,
    device_id: raw.device_id || raw.device || latestData?.device_id || 'unknown-device',
    device_name: raw.device_name || raw.deviceName || latestData?.device_name || null,
    school_id: raw.school_id || latestData?.school_id || 'unknown-school',
    bus_id: raw.bus_id || latestData?.bus_id || 'unknown-bus',
    trip_id: raw.trip_id || latestData?.trip_id || 'unknown-trip',
    firmware_version: raw.firmware_version || latestData?.firmware_version || 'unknown',
    sequence_number: raw.sequence_number ?? raw.sequenceNumber ?? latestData?.sequence_number ?? null,
    timestamp: timestampValue,
    received_at: now,
    last_seen_iso: new Date(now).toISOString(),
    vehicle_status: vehicleStatus,
    gps_valid: gpsValid,
    gps: displayGps,
    gps_last_known: !gpsValid && Boolean(lastValidGps),
    imu_valid: Boolean(raw.imu_valid ?? raw.imuValid ?? raw.valid ?? hasImuData),
    speed_kmph: toNumber(raw.speed_kmph ?? gps.speed_kmph),
    heading: toNumber(raw.heading ?? gps.heading),
    battery_voltage: raw.battery_voltage ?? latestData?.battery_voltage ?? null,
    network_status: raw.network_status || (cloudConnected ? 'CONNECTED' : 'DISCONNECTED'),
    component_status: {
      gps: componentStatus.gps || (gpsValid ? 'ACTIVE' : 'ERROR'),
      imu: componentStatus.imu || (hasImuData ? 'ACTIVE' : latestData?.component_status?.imu || 'UNKNOWN'),
      rfid: componentStatus.rfid || (rfid ? 'ACTIVE' : latestData?.component_status?.rfid || 'UNKNOWN'),
      wifi: componentStatus.wifi || (cloudConnected ? 'CONNECTED' : 'DISCONNECTED'),
      mqtt_or_cloud: componentStatus.mqtt_or_cloud || componentStatus.mqtt || (cloudConnected ? 'CONNECTED' : 'DISCONNECTED')
    },
    imu,
    rfid,
    event: {
      active: Boolean(event.active ?? (topic.endsWith('/events') && event.type && event.type !== 'NONE')),
      type: event.type || 'NONE',
      priority: Boolean(event.priority)
    },
    device_timestamp_ms: timestampDate.getTime(),
    is_offline: false
  };
}

async function persistDevice(data) {
  if (!databaseConnected) return;
  await models.Device.findOneAndUpdate(
    { device_id: data.device_id },
    {
      device_id: data.device_id,
      device_name: data.device_name,
      bus_id: data.bus_id,
      firmware_version: data.firmware_version,
      vehicle_status: data.vehicle_status,
      network_status: data.network_status,
      component_status: data.component_status,
      last_seen_at: new Date(data.received_at),
      last_payload: data
    },
    { upsert: true, new: true }
  );
}

async function persistGps(data, raw) {
  if (!databaseConnected || !data.gps_valid) return;
  await models.GpsPoint.create({
    device_id: data.device_id,
    bus_id: data.bus_id,
    trip_id: data.trip_id,
    timestamp: new Date(data.device_timestamp_ms),
    gps: data.gps,
    raw
  });
}

async function persistMotion(data, raw) {
  if (!databaseConnected || !data.imu_valid) return;
  await models.MotionSample.create({
    device_id: data.device_id,
    timestamp: new Date(data.device_timestamp_ms),
    imu: data.imu,
    raw
  });
}

async function persistEvent(data, raw) {
  if (!databaseConnected || !data.event.active) return;
  await models.DeviceEvent.create({
    device_id: data.device_id,
    bus_id: data.bus_id,
    type: data.event.type,
    priority: data.event.priority,
    timestamp: new Date(data.device_timestamp_ms),
    gps: data.gps,
    speed_kmph: data.speed_kmph,
    raw
  });
}

async function upsertRfidCard(cardData) {
  const uid = normalizeCardUid(cardData.uid);
  if (!uid) return null;
  const nowIso = new Date().toISOString();

  const existing = rfidCards[uid] || {
    uid,
    name: null,
    fullName: null,
    firstSeen: nowIso,
    lastSeen: null,
    scanCount: 0
  };
  const merged = {
    ...existing,
    ...cardData,
    uid,
    name: cardData.name || cardData.fullName || existing.name || null,
    fullName: cardData.fullName || cardData.name || existing.fullName || null,
    updatedAt: nowIso
  };
  rfidCards[uid] = merged;
  saveJsonFile(RFID_STORE_FILE, rfidCards);

  if (databaseConnected) {
    const saved = await models.RfidCard.findOneAndUpdate(
      { uid },
      { $set: merged, $setOnInsert: { firstSeen: new Date() } },
      { upsert: true, new: true }
    );
    return saved.toObject();
  }

  return merged;
}

async function registerRfidScan(rfid, context = {}, raw = {}) {
  const uid = normalizeCardUid(rfid?.uid);
  if (!uid) return null;

  const nowIso = new Date().toISOString();
  const existing = rfidCards[uid] || {
    uid,
    name: null,
    fullName: null,
    firstSeen: nowIso,
    lastSeen: null,
    scanCount: 0
  };
  const card = {
    ...existing,
    uid,
    name: rfid.name || existing.name || existing.fullName || null,
    fullName: rfid.name || existing.fullName || existing.name || null,
    lastSeen: nowIso,
    scanCount: (existing.scanCount || 0) + 1
  };
  rfidCards[uid] = card;
  saveJsonFile(RFID_STORE_FILE, rfidCards);

  if (databaseConnected) {
    await models.RfidCard.findOneAndUpdate(
      { uid },
      {
        $set: {
          name: card.name,
          fullName: card.fullName,
          lastSeen: new Date(nowIso)
        },
        $inc: { scanCount: 1 },
        $setOnInsert: { firstSeen: new Date(nowIso) }
      },
      { upsert: true }
    );
  }

  const gpsLocation = context.gps && typeof context.gps === 'object'
    ? {
        lat: toNumber(context.gps.lat, null),
        lon: toNumber(context.gps.lon, null),
        speed_kmph: toNumber(context.gps.speed_kmph, null),
        altitude_m: toNumber(context.gps.altitude_m ?? context.altitude_m, null)
      }
    : null;

  const scan = {
    uid,
    name: card.name,
    fullName: card.fullName,
    assigned: Boolean(card.name || card.fullName),
    reader: rfid.reader || 'RC522',
    present: Boolean(rfid.present ?? true),
    known: Boolean(card.name || card.fullName),
    bus_id: context.bus_id || null,
    trip_id: context.trip_id || null,
    device_id: context.device_id || null,
    device_name: context.device_name || null,
    timestamp: nowIso,
    vehicle_status: context.vehicle_status || null,
    gps: gpsLocation,
    altitude_m: gpsLocation?.altitude_m ?? null
  };

  latestRfidScan = scan;
  rfidScans.unshift(scan);
  if (rfidScans.length > 100) rfidScans.pop();

  if (databaseConnected) {
    await models.Attendance.create({
      uid,
      name: scan.name || scan.fullName,
      device_id: scan.device_id,
      device_name: scan.device_name,
      bus_id: scan.bus_id,
      trip_id: scan.trip_id,
      timestamp: new Date(nowIso),
      gps: scan.gps,
      altitude_m: scan.altitude_m,
      raw
    });
  }

  return scan;
}

function rfidSnapshot() {
  const cards = Object.values(rfidCards).sort((a, b) => {
    const aTime = new Date(a.lastSeen || a.updatedAt || a.firstSeen || 0).getTime();
    const bTime = new Date(b.lastSeen || b.updatedAt || b.firstSeen || 0).getTime();
    return bTime - aTime;
  });
  return {
    latest: latestRfidScan,
    cards,
    scans: rfidScans.slice(0, 25)
  };
}

function currentStatus() {
  const now = Date.now();
  const lastSeenMs = latestData?.received_at || 0;
  const offline = !latestData || now - lastSeenMs > OFFLINE_AFTER_MS;
  return {
    connected: Boolean(latestData) && !offline,
    cloudConnected,
    databaseConnected,
    vehicleStatus: offline ? 'OFFLINE' : latestData.vehicle_status,
    lastSeen: latestData?.last_seen_iso || null,
    lastSeenAgeMs: latestData ? now - lastSeenMs : null,
    dataPoints: dataHistory.length,
    busId: latestData?.bus_id || null,
    speedKmph: latestData?.speed_kmph || 0,
    gps: latestData?.gps || null,
    componentStatus: latestData?.component_status || null,
    batteryVoltage: latestData?.battery_voltage || null,
    networkStatus: offline ? 'OFFLINE' : latestData?.network_status || 'DISCONNECTED',
    rfid: latestRfidScan,
    wifiPortal: wifiSnapshot(),
    activeAlerts: eventAlerts.slice(0, 10)
  };
}

async function handleTelemetry(topic, raw) {
  const data = normalizeTelemetry(raw, topic);
  if (topic.endsWith('/status') && raw.status === 'offline') {
    data.vehicle_status = 'OFFLINE';
    data.network_status = 'DISCONNECTED';
  }

  if (data.rfid) {
    data.rfid = await registerRfidScan(data.rfid, {
      device_id: data.device_id,
      device_name: data.device_name,
      bus_id: data.bus_id,
      trip_id: data.trip_id,
      vehicle_status: data.vehicle_status,
      gps: data.gps,
      altitude_m: data.gps?.altitude_m
    }, raw);
    data.component_status.rfid = 'ACTIVE';
  }

  latestData = { ...(latestData || {}), ...data };
  if (topic.endsWith('/gps') && latestData) latestData.gps = data.gps;
  if (topic.endsWith('/mpu9250') && latestData) latestData.imu = data.imu;

  if (data.event.active) {
    eventAlerts.unshift({
      type: data.event.type,
      priority: data.event.priority,
      bus_id: data.bus_id,
      timestamp: data.last_seen_iso,
      speed_kmph: data.speed_kmph,
      gps: data.gps
    });
    if (eventAlerts.length > 50) eventAlerts.pop();
  }

  dataHistory.unshift(latestData);
  if (dataHistory.length > 100) dataHistory.pop();

  await Promise.allSettled([
    persistDevice(latestData),
    persistGps(data, raw),
    persistMotion(data, raw),
    persistEvent(data, raw)
  ]);

  console.log(
    `[${new Date().toLocaleTimeString()}] ${topic} device=${data.device_id} ` +
    `status=${data.vehicle_status} gps=${data.gps_valid ? 'valid' : 'invalid'} rfid=${data.rfid?.uid || '--'}`
  );
}

const client = mqtt.connect(BROKER);

client.on('connect', () => {
  cloudConnected = true;
  console.log(`Connected to MQTT broker: ${BROKER}`);
  const topics = [LEGACY_TOPIC, `${TRACKER_ROOT}/#`];
  client.subscribe(topics, (err) => {
    if (err) {
      console.error('MQTT subscribe failed:', err.message);
      return;
    }
    console.log(`Subscribed to topics: ${topics.join(', ')}`);
  });
});

client.on('close', () => {
  cloudConnected = false;
});

client.on('error', (err) => {
  cloudConnected = false;
  console.error('MQTT error:', err.message);
});

client.on('message', (topic, message) => {
  try {
    const parsed = JSON.parse(message.toString());
    handleTelemetry(topic, parsed).catch((err) => {
      console.error('Telemetry persistence error:', err.message);
    });
  } catch (err) {
    console.error('Error parsing MQTT message:', err.message);
  }
});

app.get('/api/latest', (req, res) => {
  if (!latestData) {
    res.json({ message: 'Waiting for data from ESP32...' });
    return;
  }
  const status = currentStatus();
  res.json(status.connected ? latestData : { ...latestData, vehicle_status: 'OFFLINE', is_offline: true });
});

app.get('/api/history', (req, res) => {
  res.json(dataHistory);
});

app.get('/api/status', (req, res) => {
  res.json(currentStatus());
});

app.get('/api/alerts', (req, res) => {
  res.json(eventAlerts);
});

app.get('/api/rfid', async (req, res) => {
  if (!databaseConnected) {
    res.json(rfidSnapshot());
    return;
  }
  const [cards, scans] = await Promise.all([
    models.RfidCard.find().sort({ lastSeen: -1, updatedAt: -1 }).limit(100).lean(),
    models.Attendance.find().sort({ timestamp: -1 }).limit(25).lean()
  ]);
  res.json({ latest: latestRfidScan, cards, scans });
});

app.get('/api/attendance', async (req, res) => {
  if (!databaseConnected) {
    res.json(rfidScans.slice(0, 100));
    return;
  }
  const records = await models.Attendance.find().sort({ timestamp: -1 }).limit(200).lean();
  res.json(records);
});

app.get('/api/devices', async (req, res) => {
  if (!databaseConnected) {
    res.json(latestData ? [latestData] : []);
    return;
  }
  res.json(await models.Device.find().sort({ last_seen_at: -1 }).lean());
});

app.get('/api/gps', async (req, res) => {
  if (!databaseConnected) {
    res.json(dataHistory.filter((item) => item.gps_valid).map((item) => item.gps));
    return;
  }
  res.json(await models.GpsPoint.find().sort({ timestamp: -1 }).limit(500).lean());
});

app.get('/api/motion', async (req, res) => {
  if (!databaseConnected) {
    res.json(dataHistory.map((item) => item.imu).filter(Boolean).slice(0, 100));
    return;
  }
  res.json(await models.MotionSample.find().sort({ timestamp: -1 }).limit(500).lean());
});

app.get('/api/wifi', (req, res) => {
  res.json(wifiSnapshot());
});

app.post('/api/wifi', (req, res) => {
  const snapshot = saveAndPublishWifiConfig(req.body.ssid, req.body.password);
  if (!snapshot) {
    res.status(400).json({ error: 'SSID and a password of at least 8 characters are required' });
    return;
  }
  res.json(snapshot);
});

app.post('/api/rfid', async (req, res) => {
  const cardData = cardFromBody(req.body, req.body.uid);
  if (!cardData || !cardData.fullName) {
    res.status(400).json({ error: 'uid and fullName/name are required' });
    return;
  }
  const card = await upsertRfidCard(cardData);
  res.json({ card, ...rfidSnapshot() });
});

app.put('/api/rfid/:uid', async (req, res) => {
  const cardData = cardFromBody(req.body, req.params.uid);
  if (!cardData || !cardData.fullName) {
    res.status(400).json({ error: 'fullName/name is required' });
    return;
  }
  const card = await upsertRfidCard(cardData);
  res.json({ card, ...rfidSnapshot() });
});

app.post('/api/rfid/:uid/ignore', async (req, res) => {
  const card = await upsertRfidCard({ uid: req.params.uid, ignored: true });
  res.json({ card, ...rfidSnapshot() });
});

app.post('/api/rfid/scan', async (req, res) => {
  const scan = await registerRfidScan({
    uid: req.body.uid,
    name: req.body.name,
    reader: req.body.reader || 'Manual',
    present: true
  }, {
    bus_id: req.body.bus_id,
    trip_id: req.body.trip_id,
    device_id: req.body.device_id
  }, req.body);

  if (!scan) {
    res.status(400).json({ error: 'uid is required' });
    return;
  }
  res.json({ scan, ...rfidSnapshot() });
});

app.get('/', (req, res) => {
  res.sendFile(DASHBOARD_FILE);
});

connectDatabase().finally(() => {
  app.listen(PORT, () => {
    console.log(`Server running on http://localhost:${PORT}`);
    console.log(`MQTT broker: ${BROKER}`);
    console.log(`Legacy topic: ${LEGACY_TOPIC}`);
    console.log(`Tracker topics: ${TRACKER_ROOT}/#`);
    console.log(`Command topic: ${COMMAND_TOPIC}`);
  });
});
