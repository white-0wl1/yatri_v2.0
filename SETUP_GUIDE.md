# 🚀 YATRI Complete Setup Guide

## ✅ Improvements Made

### 1. **Enhanced Provisioning Portal** (ESP32)
- ✨ Beautiful modern UI with gradient design
- 📡 **WiFi Network Scanner** - Shows available networks with signal strength
- 🎚️ Signal strength bars for easy network selection
- ⚡ Auto-scanning every 15 seconds
- 📝 Better error handling and status messages
- ✓ Auto-redirect after successful setup

### 2. **Enhanced Backend** (Node.js)
- 📊 Better logging with emojis and clear indicators
- 🔍 New `/api/diagnostics` endpoint for debugging
- 📡 MQTT connection monitoring with real-time status
- 🔄 Detailed error messages
- 📈 Memory and performance metrics

### 3. **Enhanced Dashboard** (Frontend)
- 🟢 Real-time status indicators
- 📊 Backend, MQTT, Socket.IO, and Data status display
- 🔗 Easy access to diagnostics
- 📝 Better console logging
- 🎯 Clear visual feedback

---

## 📋 Step-by-Step Setup

### **Phase 1: Flash New Firmware**

#### 1.1 Close the Monitor (if running)
```bash
# If you have ESP-IDF Monitor running, stop it (Ctrl+C in that terminal)
# Then wait 2 seconds for the port to be released
```

#### 1.2 Flash the Device
```bash
# In VS Code terminal, run:
cd /Users/2bins/YATRI
source /Users/2bins/esp/esp-idf/export.sh
idf.py flash
```

#### 1.3 Monitor the Flash
```bash
# After flashing, monitor the device:
idf.py monitor
# You should see: "Provisioning portal active. Connect to SSID=Tracker_Setup"
```

---

### **Phase 2: Configure WiFi (NEW - Much Better!)**

#### 2.1 Connect to Provisioning AP
On your laptop/phone:
```
WiFi Network: Tracker_Setup
Password: 12345678
```

#### 2.2 Open the Setup Portal
```
URL: http://192.168.4.1
```

#### 2.3 Use the New Smart Setup
1. **Available Networks** - See all WiFi networks with signal strength 📶
   - Networks sorted by signal strength (strongest first)
   - Green bars show signal quality
2. **Select Your WiFi** - Click on your home WiFi network
3. **Enter Password** - Type your WiFi password
4. **Optional: MQTT Settings**
   - Broker: `broker.hivemq.com` (leave default)
   - Port: `1883` (default)
   - Username: (leave empty if not needed)
   - Password: (leave empty if not needed)
5. **Device Name** - Give it a name like "Bus Tracker 01"
6. **Save & Connect** - Click button and wait

#### 2.4 Device Reboots
- You'll see: "Settings saved! Device is rebooting..."
- Tracker_Setup WiFi disappears
- Device connects to your WiFi and MQTT broker

---

### **Phase 3: Verify Backend is Running**

```bash
# In another terminal:
cd "/Users/2bins/YATRI/backend 2"
npm start

# Should show:
# 🚀 YATRI Backend Starting...
# 📊 Database: ✓ In-Memory (no persistence)
# 👤 Auth: 1 user(s) configured
# 📝 Configuration: MQTT=mqtt://broker.hivemq.com:1883...
# 
# ✅ YATRI Backend Ready!
#    🌐 Dashboard: http://localhost:3000
#    📊 Diagnostics: http://localhost:3000/api/diagnostics
#    📡 MQTT: mqtt://broker.hivemq.com:1883
```

---

### **Phase 4: Check Dashboard**

#### 4.1 Open Dashboard
```
URL: http://localhost:3000
Email: admin@yatri.local
Password: ChangeMe123!
```

#### 4.2 Check Status Indicators
You should see:
```
✓ Backend: Connected       ← Always on when page loads
● MQTT: Connecting...      ← Will turn green when connected
● Socket.IO: Connecting... ← Will turn green when connected
✗ Data Received: Waiting   ← Will turn green when ESP32 sends data
```

#### 4.3 Troubleshooting
If any status is red/failing:

**MQTT Status Red?**
- Check backend logs for `[MQTT]` messages
- Verify broker is accessible: `mqtt://broker.hivemq.com:1883`
- Make sure device is connected to WiFi (check router)

**Socket.IO Red?**
- Refresh browser page (F5)
- Check browser console (F12 → Console tab)
- Verify backend is running

**Data Received Red?**
- Device must be powered and connected to WiFi
- Give it 30 seconds to first connection
- Check device is publishing to `yatri/sensors` topic
- Monitor backend logs for `[MQTT] 📨 Received` messages

---

### **Phase 5: Debug Data Flow**

#### 5.1 Check Backend Diagnostics
```
Click: 📊 Diagnostics (in dashboard status bar)
Or visit: http://localhost:3000/api/diagnostics
```

This shows:
```json
{
  "backend": { "uptime": 123, "memory": {...} },
  "mqtt": { 
    "connected": true,
    "broker": "mqtt://broker.hivemq.com:1883",
    "lastMessage": { "device_id": "esp32-yatri-001", "at": "..." }
  },
  "data": {
    "devices": 1,
    "history": 45,
    "alerts": 2,
    "users": 1,
    "attendance": 0
  }
}
```

#### 5.2 Monitor MQTT Directly (Optional)
If you have `mosquitto_sub` installed:
```bash
mosquitto_sub -h broker.hivemq.com -t "yatri/sensors" -v

# Should show messages like:
# yatri/sensors {"device_id":"esp32-yatri-001","gps":{...},...}
```

#### 5.3 Check Backend Logs
Watch the backend terminal for:
- `[MQTT] ✓ Connected!` - MQTT connection successful
- `[MQTT] 📨 Received on yatri/sensors:` - Device data arriving
- `[MQTT] ✗ Error:` - Any connection errors

---

## 🔍 Common Issues & Fixes

### Issue: "Tracker_Setup WiFi still showing after form submit"
**Solution:**
1. Verify password is correct
2. Check backend logs for errors
3. Reboot device manually (power off/on)
4. Try factory reset (hold button 10 seconds)

### Issue: "MQTT says connected but no data showing"
**Solution:**
1. Device might not be publishing
2. Check device is in same WiFi network as configured
3. Check MQTT broker is accessible
4. Verify topic name matches: `yatri/sensors`

### Issue: "No WiFi networks showing in setup portal"
**Solution:**
1. Device WiFi scanner is busy
2. Try refreshing page (it auto-scans every 15 sec)
3. Move closer to WiFi router
4. Check if there are networks nearby

### Issue: "Dashboard shows error or won't load"
**Solution:**
1. Verify backend running: `npm start`
2. Check browser console (F12)
3. Try incognito/private mode
4. Clear browser cache

---

## 📊 Status Indicators Explained

| Status | Meaning | Action |
|--------|---------|--------|
| ✓ Green | Connected/OK | Everything working |
| ● Orange | Connecting/Loading | Wait 3-5 seconds |
| ✗ Red | Error/Failed | Check logs or troubleshoot |

---

## 🚨 Emergency Factory Reset

If device is stuck in provisioning mode:

### Hardware Reset
1. **Hold button on device for 10+ seconds**
2. Release - device will restart
3. WiFi settings will be erased
4. Device returns to provisioning mode
5. Start from Phase 2 again

### Via Terminal
```bash
cd /Users/2bins/YATRI
source /Users/2bins/esp/esp-idf/export.sh

# Monitor to see logs:
idf.py monitor

# In another terminal, erase:
idf.py erase-flash

# Then reflash:
idf.py flash

# And monitor again:
idf.py monitor
```

---

## 📝 Environment Variables (Optional)

To customize, create `.env` file in `backend 2/` folder:

```env
# MQTT Settings
MQTT_BROKER_URI=mqtt://broker.hivemq.com:1883
YATRI_TELEMETRY_TOPIC=yatri/sensors
YATRI_COMMAND_TOPIC=yatri/command

# Database (MongoDB - optional)
MONGODB_URI=mongodb://localhost:27017/yatri

# Auth
ADMIN_EMAIL=admin@yatri.local
ADMIN_PASSWORD=YourPassword123

# Server
PORT=3000
```

---

## ✅ Success Checklist

- [ ] Firmware built and flashed
- [ ] Device shows "Provisioning portal active"
- [ ] Can connect to Tracker_Setup WiFi
- [ ] Setup portal shows available networks
- [ ] Selected WiFi and entered password
- [ ] Device rebooted and Tracker_Setup disappeared
- [ ] Backend running (`npm start`)
- [ ] Dashboard opens and shows status
- [ ] MQTT status shows ✓ Connected
- [ ] Data status shows ✓ Live Data
- [ ] Dashboard displays metrics and charts

---

## 🎯 Next Steps

1. **Data Persistence** - Set MongoDB URI in `.env` for permanent storage
2. **Security** - Change admin password in `.env`
3. **Advanced** - Configure custom MQTT broker/topics
4. **Production** - Deploy to cloud server

---

**Questions?** Check the logs in:
- Backend console: `[MQTT]`, `[telemetry]`, `[auth]` tags
- Browser console: F12 → Console tab
- Diagnostics page: Dashboard → 📊 Diagnostics button

**Status:** All improvements deployed and ready to test! 🎉
