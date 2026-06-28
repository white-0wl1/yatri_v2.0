const mongoose = require('mongoose');
const { MONGODB_URI, DB_NAME } = require('./config');

const commonOptions = { timestamps: true, versionKey: false };

const userSchema = new mongoose.Schema({
  email: { type: String, required: true, unique: true, index: true },
  passwordHash: { type: String, required: true },
  name: { type: String, default: '' },
  role: { type: String, enum: ['admin', 'operator', 'viewer'], default: 'viewer' },
  department: { type: String, default: '' },
  phone: { type: String, default: '' },
  active: { type: Boolean, default: true },
  lastLoginAt: { type: Date, default: null }
}, commonOptions);

const deviceSchema = new mongoose.Schema({
  device_id: { type: String, required: true, unique: true, index: true },
  device_name: { type: String, default: '' },
  firmware_version: { type: String, default: 'unknown' },
  vehicle_status: { type: String, default: 'OFFLINE' },
  network_status: { type: String, default: 'DISCONNECTED' },
  component_status: { type: Object, default: {} },
  ip_address: { type: String, default: '' },
  wifi_strength: { type: Number, default: 0 },
  mqtt_status: { type: String, default: 'DISCONNECTED' },
  last_seen_at: { type: Date, default: Date.now },
  last_payload: { type: Object, default: {} }
}, commonOptions);

const userCardSchema = new mongoose.Schema({
  uid: { type: String, required: true, unique: true, index: true },
  name: { type: String, default: '' },
  fullName: { type: String, default: '' },
  studentId: { type: String, default: '' },
  employeeId: { type: String, default: '' },
  department: { type: String, default: '' },
  phone: { type: String, default: '' },
  notes: { type: String, default: '' },
  active: { type: Boolean, default: true },
  ignored: { type: Boolean, default: false },
  lastSeen: { type: Date, default: null },
  scanCount: { type: Number, default: 0 }
}, commonOptions);

const attendanceSchema = new mongoose.Schema({
  uid: { type: String, index: true },
  name: { type: String, default: '' },
  device_id: { type: String, index: true },
  device_name: { type: String, default: '' },
  department: { type: String, default: '' },
  timestamp: { type: Date, default: Date.now, index: true },
  latitude: { type: Number, default: null },
  longitude: { type: Number, default: null },
  altitude_m: { type: Number, default: null },
  raw: { type: Object, default: {} }
}, commonOptions);

const gpsPointSchema = new mongoose.Schema({
  device_id: { type: String, index: true },
  timestamp: { type: Date, default: Date.now, index: true },
  gps: { type: Object, default: {} },
  raw: { type: Object, default: {} }
}, commonOptions);

const motionEventSchema = new mongoose.Schema({
  device_id: { type: String, index: true },
  timestamp: { type: Date, default: Date.now, index: true },
  event_type: { type: String, default: 'motion' },
  imu: { type: Object, default: {} },
  raw: { type: Object, default: {} }
}, commonOptions);

const rfidEventSchema = new mongoose.Schema({
  uid: { type: String, index: true },
  device_id: { type: String, index: true },
  timestamp: { type: Date, default: Date.now, index: true },
  known: { type: Boolean, default: false },
  name: { type: String, default: '' },
  gps: { type: Object, default: {} },
  raw: { type: Object, default: {} }
}, commonOptions);

const systemLogSchema = new mongoose.Schema({
  level: { type: String, default: 'info' },
  source: { type: String, default: 'system' },
  message: { type: String, default: '' },
  metadata: { type: Object, default: {} },
  createdAt: { type: Date, default: Date.now, index: true }
}, commonOptions);

const models = {
  User: mongoose.model('User', userSchema),
  Device: mongoose.model('Device', deviceSchema),
  RfidCard: mongoose.model('RfidCard', userCardSchema),
  Attendance: mongoose.model('Attendance', attendanceSchema),
  GpsPoint: mongoose.model('GpsPoint', gpsPointSchema),
  MotionEvent: mongoose.model('MotionEvent', motionEventSchema),
  RfidEvent: mongoose.model('RfidEvent', rfidEventSchema),
  SystemLog: mongoose.model('SystemLog', systemLogSchema)
};

async function connectDatabase() {
  if (!MONGODB_URI) {
    return false;
  }

  try {
    await mongoose.connect(MONGODB_URI, {
      dbName: DB_NAME,
      serverSelectionTimeoutMS: 5000,
      autoIndex: true
    });
    return true;
  } catch (error) {
    console.warn('MongoDB unavailable, continuing with in-memory fallback:', error.message);
    return false;
  }
}

module.exports = {
  connectDatabase,
  models
};
