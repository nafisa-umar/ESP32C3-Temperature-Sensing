# ESP32C3-Temperature-Sensing

Duty-cycled ESP32-C3 temperature-monitoring network with a shared alarm. Two sensor boards report their internal chip temperature over ESP-NOW to a USB gateway. Node-RED bridges the gateway to a local MQTT broker (Mosquitto) and a live dashboard. B31OT Internet of Things coursework, Heriot-Watt University, 2026.

## How it works

```
Sensor A ─┐  ESP-NOW              USB serial            MQTT
          ├──────────► Gateway C ───────────► Node-RED ◄──────► Mosquitto ◄──► Dashboard
Sensor B ─┘  (channel 1)          (JSON lines)  (bridge)                       (Node-RED Dashboard 2.0)
```

- **Sensors (A, B):** wake every 5 s, read the chip temperature, blink the LED for 100 ms, send a report, listen 700 ms for commands, then deep-sleep. Each decides its own local alarm with 1 °C hysteresis.
- **Gateway (C):** USB-powered and always awake. Forwards reports, queues commands until a sensor's next report, tracks which sensors are online, runs the collective alarm and rotates the indicator role.
- **Node-RED:** routes each JSON line to an MQTT topic, forwards dashboard commands to the gateway, and logs all traffic to CSV for testing.

## Repository layout

| Folder | Contents |
|---|---|
| `firmware/Board_A`, `firmware/Board_B` | Sensor sketches (identical apart from the board name) |
| `firmware/Board_C` | Gateway sketch |
| `node-red/flows.json` | Node-RED flows: bridge (Flow 2), dashboard, CSV logger. Flow 1 is an old lab flow and is disabled. |
| `test_data/` | CSV logs from the evaluation runs (T1 duty-cycled, T2 always-awake, T3/T4 commands and alarms, failure tests) |

## Hardware

- 3 × ESP32-C3 SuperMini boards (2 sensors, 1 gateway), USB-C data cables
- A laptop running Mosquitto and Node-RED

## Deployment

### 1. Laptop software

1. Install **Mosquitto** and start it on the default port 1883 (`127.0.0.1:1883`).
2. Install **Node.js (LTS)** and **Node-RED**, then start it with `node-red` and open http://localhost:1880.
3. In Node-RED, open **Menu → Manage palette → Install** and add:
   - `@flowfuse/node-red-dashboard` (Dashboard 2.0)
   - `node-red-node-serialport`

### 2. Flash the boards

1. Install **Arduino IDE 2.x** and the **esp32 by Espressif Systems** board package.
2. Tools settings: Board **ESP32C3 Dev Module**, **USB CDC On Boot: Enabled**.
3. Find each board's MAC address (print `WiFi.macAddress()` once) and edit the sketches:
   - `Board_A.ino` and `Board_B.ino`: set `gatewayAddress[]` to the gateway's MAC.
   - `Board_C.ino`: set `boardAMac[]` and `boardBMac[]` to the two sensors' MACs.
4. Upload `Board_A` and `Board_B` to the sensors and `Board_C` to the gateway.
   Close Node-RED's serial connection (stop Node-RED) while uploading to the gateway: only one program can use its port at a time.

### 3. Import and run the flow

1. In Node-RED: **Menu → Import**, select `node-red/flows.json`, then **Deploy**.
2. Open the serial node **gateway port** and set it to the gateway's port (`COM7` on Windows in our setup, e.g. `/dev/ttyACM0` on Linux), 115200 baud. Deploy again.
3. Open the dashboard at **http://localhost:1880/dashboard**. Readings appear within about 5 s.

### 4. Logging test runs 

On the **Logger** tab, set the run name with the inject node, then click it. Every MQTT message is appended to `C:/iotlogs/<run>.csv` (change the path in the function node on other systems). Avoid deploying during a run: it interrupts logging.

## MQTT interface

| Topic | Direction | Retained | Example payload |
|---|---|---|---|
| `iot/sensors/temperature` | Gateway → app | No | `{"sensor":"A","sequence":812,"temperature_c":33.41,"local_alarm":false,"threshold":40.00,"interval_s":5,"indicator":false}` |
| `iot/gateway/status` | Gateway → app | Yes | `{"status":"gateway","collective_alarm":false,"indicator":"","A_online":true,"B_online":true}` |
| `iot/sensors/ack` | Gateway → app | No | `{"ack":"threshold","sensor":"A","command_id":17,"status":"applied","applied_threshold":40.00}` |
| `iot/sensors/command` | App → gateway | No | `{"target":"all","command":"set_threshold","value":40}` |

Readings carry a per-sensor sequence number and are time-stamped on arrival at the laptop. Units are in the field names (°C, s).

## Configuration

| Setting | Where | Default |
|---|---|---|
| Alarm threshold | Dashboard (sent to both sensors, each confirms) | 35 °C after power-up; 40 °C used in tests |
| Sampling interval | Dashboard / `iot/sensors/command` (`set_interval`) | 5 s |
| Duty-cycled vs always-awake baseline | `#define ALWAYS_AWAKE` in the sensor sketches (0 = duty-cycled, 1 = baseline) | 0 |
| ESP-NOW channel | `WIFI_CHANNEL` in all three sketches | 1 |
| Network ID | `PAIR_ID` in all three sketches | `0xB31A2026` |
| Gateway status period | `STATUS_INTERVAL_MS` in `Board_C.ino` | 2000 ms |
| Sensor offline timeout | Gateway: 2 × interval + 2 s | 12 s |
| Gateway SILENT watchdog | Trigger node in Node-RED | 6 s |

After a sensor reset, the gateway restores its threshold and interval automatically from the settings carried in its next report.

## Adding a sensor

1. Copy a sensor sketch and set its board name.
2. In `Board_C.ino`, add its MAC address and a new sensor entry (peer, state and online flag).
3. Add a text widget for it on the dashboard.

## Libraries and tools

- [Arduino-ESP32 core](https://github.com/espressif/arduino-esp32) (ESP-NOW, Wi-Fi, deep sleep)
- [Node-RED](https://nodered.org/), [Node-RED Dashboard 2.0](https://dashboard.flowfuse.com/), [node-red-node-serialport](https://flows.nodered.org/node/node-red-node-serialport)
- [Eclipse Mosquitto](https://mosquitto.org/)
