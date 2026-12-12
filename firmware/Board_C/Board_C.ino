#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <string.h>

// Sensor MAC addresses
uint8_t boardAMac[] = {
  0x90, 0x70, 0x69, 0xAB, 0xCB, 0x80
};

uint8_t boardBMac[] = {
  0xE0, 0x72, 0xA1, 0x22, 0x38, 0x9C
};



const uint32_t PAIR_ID = 0xB31A2026;
const int WIFI_CHANNEL = 1;

#define PACKET_THRESHOLD_COMMAND 1
#define PACKET_INDICATOR_COMMAND 2
#define PACKET_INTERVAL_COMMAND 3

#define PACKET_THRESHOLD_ACK 4
#define PACKET_INDICATOR_ACK 5
#define PACKET_INTERVAL_ACK 6

struct __attribute__((packed)) NodeReport {
  uint32_t pair_id;
  uint32_t sequence;
  float temperature_c;
  bool localAlarmActive;
  float threshold;      // threshold currently applied
  uint8_t interval_s;   // sampling interval currently applied
  bool indicatorOn;     // currently acting as the alarm indicator
};

struct __attribute__((packed)) ThresholdCommandPacket {
  uint32_t pair_id;
  uint32_t command_id;
  uint8_t type;
  float new_threshold;
};

struct __attribute__((packed)) IndicatorCommandPacket {
  uint32_t pair_id;
  uint32_t command_id;
  uint8_t type;
  bool assigned;
};

struct __attribute__((packed)) IntervalCommandPacket {
  uint32_t pair_id;
  uint32_t command_id;
  uint8_t type;
  uint32_t interval_s;
};

struct __attribute__((packed)) AckPacket {
  uint32_t pair_id;
  uint32_t command_id;
  uint8_t type;
  uint8_t status;
  float applied_threshold;
};

// Variables for received data
NodeReport tempCommand;
uint8_t receivedMac[6];
volatile bool newTempReceived = false;

// Variables for received acknowledgements
AckPacket receivedAck;
uint8_t ackSenderMac[6];
volatile bool newAckReceived = false;

// Variables for incoming commands
uint32_t nextCommandId = 1;

struct PendingCommand {
  bool pending;
  ThresholdCommandPacket command;
};

PendingCommand pendingA = {};
PendingCommand pendingB = {};

// Pending indicator commands
struct PendingIndicatorCommand {
  bool pending;
  IndicatorCommandPacket command;
};

PendingIndicatorCommand indicatorA = {};
PendingIndicatorCommand indicatorB = {};

struct PendingIntervalCommand {
  bool pending;
  IntervalCommandPacket command;
};

PendingIntervalCommand intervalA = {};
PendingIntervalCommand intervalB = {};

// Latest state reported by each sensor
struct SensorState {
  bool seen = false;
  bool localAlarmActive = false;
  uint32_t lastSeenMs = 0;
  uint32_t intervalS = 5;

};

SensorState sensorA = {};
SensorState sensorB = {};

// Collective alarm coordination
bool collectiveAlarmActive = false;

char indicatorSensor = '\0';
char lastIndicatorSensor = '\0';

// Desired shared settings (set from the dashboard, or learned from the first sensor)
float desiredThreshold = 0;
uint32_t desiredIntervalS = 0;
bool thresholdKnown = false;
bool intervalKnown = false;
unsigned long lastStatusMs = 0;
const unsigned long STATUS_INTERVAL_MS = 2000;

// Buffer for commands received over USB Serial
char serialBuffer[128];
uint8_t serialBufferIndex = 0;

void onDataRecv(
  const esp_now_recv_info_t* info,
  const uint8_t* data,
  int len
) {
  // Identify the sending sensor
  bool fromBoardA =
    memcmp(info->src_addr, boardAMac, 6) == 0;

  bool fromBoardB =
    memcmp(info->src_addr, boardBMac, 6) == 0;

  // Ignore unknown senders
  if (!fromBoardA && !fromBoardB) {
    return;
  }

  // Handle temperature packets
  if (len == sizeof(NodeReport)) {
  memcpy(&tempCommand, data, sizeof(NodeReport));
  memcpy(receivedMac, info->src_addr, 6);
  newTempReceived = true;
}

  // Handle acknowledgement packets
  else if (len == sizeof(AckPacket)) {
    AckPacket ack;
    memcpy(&ack, data, sizeof(AckPacket));

    // Check the experiment's pair ID
    if (ack.pair_id != PAIR_ID) {
      return;
    }

    memcpy(&receivedAck, &ack, sizeof(AckPacket));
    memcpy(ackSenderMac, info->src_addr, 6);
    newAckReceived = true;
  }
}

void queueThresholdCommand(char sensor, float threshold) {
  PendingCommand* destination =
    (sensor == 'A') ? &pendingA : &pendingB;

  destination->command.pair_id = PAIR_ID;
  destination->command.command_id = nextCommandId++;
  destination->command.type = PACKET_THRESHOLD_COMMAND;
  destination->command.new_threshold = threshold;
  destination->pending = true;

  Serial.print("Command queued for Board ");
  Serial.print(sensor);
  Serial.print(" | Command ID: ");
  Serial.print(destination->command.command_id);
  Serial.print(" | Threshold: ");
  Serial.println(threshold, 2);
}

void queueIntervalCommand(char sensor, uint32_t seconds) {
  PendingIntervalCommand* destination =
    (sensor == 'A') ? &intervalA : &intervalB;

  destination->command.pair_id = PAIR_ID;
  destination->command.command_id = nextCommandId++;
  destination->command.type = PACKET_INTERVAL_COMMAND;
  destination->command.interval_s = seconds;
  destination->pending = true;

  Serial.print("Interval command queued for Board ");
  Serial.print(sensor);
  Serial.print(" | Command ID: ");
  Serial.print(destination->command.command_id);
  Serial.print(" | Interval (s): ");
  Serial.println(seconds);
}

void processSerialCommand() {
  char* target = strstr(serialBuffer, "\"target\":\"");
  char* command = strstr(serialBuffer, "\"command\":\"");
  char* value = strstr(serialBuffer, "\"value\":");

  if (target == nullptr || command == nullptr || value == nullptr) {
    Serial.println("ERROR: Invalid command format.");
    return;
  }

  target += strlen("\"target\":\"");
  command += strlen("\"command\":\"");
  value += strlen("\"value\":");

    bool isThreshold = strncmp(command, "set_threshold", 13) == 0;
  bool isInterval  = strncmp(command, "set_interval", 12) == 0;

  if (!isThreshold && !isInterval) {
    Serial.println("ERROR: Unknown command.");
    return;
  }

  float number = atof(value);

  if (isThreshold && (number < -30.0 || number > 100.0)) {
    Serial.println("ERROR: Threshold outside valid range.");
    return;
  }
  if (isInterval && (number < 2 || number > 60)) {
    Serial.println("ERROR: Interval outside 2-60 s.");
    return;
  }

  // Which sensors is this for?
  bool toA = (*target == 'A') || strncmp(target, "all", 3) == 0;
  bool toB = (*target == 'B') || strncmp(target, "all", 3) == 0;

  if (!toA && !toB) {
    Serial.println("ERROR: Unknown target sensor.");
    return;
  }

    if (isThreshold) {
    desiredThreshold = number;
    thresholdKnown = true;
    if (toA) queueThresholdCommand('A', number);
    if (toB) queueThresholdCommand('B', number);
  } else {
    desiredIntervalS = (uint32_t)number;
    intervalKnown = true;
    if (toA) queueIntervalCommand('A', (uint32_t)number);
    if (toB) queueIntervalCommand('B', (uint32_t)number);
  }
}


void forwardPendingCommand(const uint8_t* sensorMac) {
  PendingCommand* pending = nullptr;
  char sensorName = '?';

  if (memcmp(sensorMac, boardAMac, 6) == 0) {
    pending = &pendingA;
    sensorName = 'A';
  } else if (memcmp(sensorMac, boardBMac, 6) == 0) {
    pending = &pendingB;
    sensorName = 'B';
  }

  if (pending == nullptr || !pending->pending) {
    return;
  }

  esp_err_t result = esp_now_send(
  sensorMac,
  (uint8_t*)&pending->command,
  sizeof(ThresholdCommandPacket)
);

  if (result == ESP_OK) {
    Serial.print("Pending command forwarded to Board ");
    Serial.print(sensorName);

    Serial.print(" | Command ID: ");
    Serial.println(pending->command.command_id);
  } else {
    Serial.print("ERROR: Command forwarding failed. Code: ");
    Serial.println(result);
  }
}

void queueIndicatorCommand(char target, bool assigned) {

  PendingIndicatorCommand* destination;

  if (target == 'A') {
    destination = &indicatorA;
  }
  else if (target == 'B') {
    destination = &indicatorB;
  }
  else {
    return;
  }

  destination->command.pair_id = PAIR_ID;
  destination->command.command_id = nextCommandId++;
  destination->command.type = PACKET_INDICATOR_COMMAND;
  destination->command.assigned = assigned;

  destination->pending = true;

  Serial.print("Indicator command queued for Board ");
  Serial.print(target);
  Serial.print(": ");
  Serial.println(assigned ? "ASSIGN" : "REVOKE");
}


void forwardPendingIndicatorCommand(const uint8_t* sensorMac) {

  PendingIndicatorCommand* pending = nullptr;
  char sensorName = '?';

  if (memcmp(sensorMac, boardAMac, 6) == 0) {
    pending = &indicatorA;
    sensorName = 'A';
  }
  else if (memcmp(sensorMac, boardBMac, 6) == 0) {
    pending = &indicatorB;
    sensorName = 'B';
  }

  if (pending == nullptr || !pending->pending) {
    return;
  }

  esp_err_t result = esp_now_send(
    sensorMac,
    (uint8_t*)&pending->command,
    sizeof(IndicatorCommandPacket)
  );

  if (result == ESP_OK) {
    Serial.print("Indicator command forwarded to Board ");
    Serial.print(sensorName);
    Serial.print(" | Command ID: ");
    Serial.println(pending->command.command_id);
  }
  else {
    Serial.print("Indicator forwarding failed: ");
    Serial.println(result);
  }
}

void forwardPendingIntervalCommand(const uint8_t* sensorMac) {

  PendingIntervalCommand* pending = nullptr;
  char sensorName = '?';

  if (memcmp(sensorMac, boardAMac, 6) == 0) {
    pending = &intervalA;
    sensorName = 'A';
  }
  else if (memcmp(sensorMac, boardBMac, 6) == 0) {
    pending = &intervalB;
    sensorName = 'B';
  }

  if (pending == nullptr || !pending->pending) {
    return;
  }

  esp_err_t result = esp_now_send(
    sensorMac,
    (uint8_t*)&pending->command,
    sizeof(IntervalCommandPacket)
  );

  if (result == ESP_OK) {
    Serial.print("Interval command forwarded to Board ");
    Serial.print(sensorName);
    Serial.print(" | Command ID: ");
    Serial.println(pending->command.command_id);
  }
  else {
    Serial.print("Interval forwarding failed: ");
    Serial.println(result);
  }
}

bool sensorIsFresh(const SensorState& sensor) {
  // Allow just over two missed samples at this sensor's current interval
  uint32_t timeoutMs = sensor.intervalS * 2000UL + 2000UL;   // 5 s -> 12 s, same as before
  return sensor.seen &&
         (uint32_t)(millis() - sensor.lastSeenMs) <= timeoutMs;
}

char selectIndicator() {

  bool aAvailable = sensorIsFresh(sensorA);
  bool bAvailable = sensorIsFresh(sensorB);

  if (!aAvailable && !bAvailable) {
    return '\0';
  }

  if (aAvailable && !bAvailable) {
    return 'A';
  }

  if (bAvailable && !aAvailable) {
    return 'B';
  }

  // Both sensors are available: alternate responsibility
  return lastIndicatorSensor == 'A' ? 'B' : 'A';
}


void updateCollectiveAlarm() {

  bool aFresh = sensorIsFresh(sensorA);
  bool bFresh = sensorIsFresh(sensorB);

  // Either sensor can activate the collective alarm
  if (sensorA.localAlarmActive || sensorB.localAlarmActive) {

    if (!collectiveAlarmActive) {
      collectiveAlarmActive = true;
      Serial.println("COLLECTIVE ALARM ACTIVATED");
    }
  }

  // Clear only when both sensors have recently reported CLEAR
  if (collectiveAlarmActive &&
      aFresh && bFresh &&
      !sensorA.localAlarmActive &&
      !sensorB.localAlarmActive) {

    collectiveAlarmActive = false;

    Serial.println("COLLECTIVE ALARM CLEARED");

    if (indicatorSensor != '\0') {
      queueIndicatorCommand(indicatorSensor, false);
}

    indicatorSensor = '\0';
    return;
  }

  if (!collectiveAlarmActive) {
    return;
  }

  // Reassign if there is no indicator or the current one is unavailable
  bool currentIndicatorFresh =
    indicatorSensor == 'A' ? aFresh :
    indicatorSensor == 'B' ? bFresh :
    false;

  if (indicatorSensor == '\0' || !currentIndicatorFresh) {

    char newIndicator = selectIndicator();

    if (newIndicator != '\0') {

      if (indicatorSensor != '\0') {
        queueIndicatorCommand(indicatorSensor, false);
}

      queueIndicatorCommand(newIndicator, true);

      indicatorSensor = newIndicator;
      lastIndicatorSensor = newIndicator;

      Serial.print("Collective alarm indicator: Board ");
      Serial.println(newIndicator);
    }
  }
}

// Compare what a sensor reports with what it should be using, and queue fixes
void reconcileSensor(char name, SensorState* s, const NodeReport& p) {

  PendingCommand* thr = (name == 'A') ? &pendingA : &pendingB;
  PendingIntervalCommand* itv = (name == 'A') ? &intervalA : &intervalB;
  PendingIndicatorCommand* ind = (name == 'A') ? &indicatorA : &indicatorB;

  // The sensor tells us its real interval, so the offline timeout always matches
  s->intervalS = p.interval_s;

  // Threshold
  if (!thresholdKnown) {                 // e.g. Board C just restarted: learn it
    desiredThreshold = p.threshold;
    thresholdKnown = true;
  } else if (fabs(p.threshold - desiredThreshold) > 0.01 && !thr->pending) {
    Serial.printf("RESYNC: Board %c threshold %.2f -> %.2f\n",
                  name, p.threshold, desiredThreshold);
    queueThresholdCommand(name, desiredThreshold);
  }

  // Sampling interval
  if (!intervalKnown) {
    desiredIntervalS = p.interval_s;
    intervalKnown = true;
  } else if (p.interval_s != desiredIntervalS && !itv->pending) {
    Serial.printf("RESYNC: Board %c interval %u -> %u s\n",
                  name, p.interval_s, (unsigned)desiredIntervalS);
    queueIntervalCommand(name, desiredIntervalS);
  }

  // Indicator role
  bool shouldBeIndicator = (indicatorSensor == name);
  if (p.indicatorOn != shouldBeIndicator && !ind->pending) {
    Serial.printf("RESYNC: Board %c indicator %s -> %s\n", name,
                  p.indicatorOn ? "on" : "off", shouldBeIndicator ? "on" : "off");
    queueIndicatorCommand(name, shouldBeIndicator);
  }
}

void publishStatus() {
  Serial.print("{\"status\":\"gateway\",\"collective_alarm\":");
  Serial.print(collectiveAlarmActive ? "true" : "false");
  Serial.print(",\"indicator\":\"");
  if (indicatorSensor != '\0') {
    Serial.print(indicatorSensor);   // "A", "B", or "" for none
  }
  Serial.print("\",\"A_online\":");
  Serial.print(sensorIsFresh(sensorA) ? "true" : "false");
  Serial.print(",\"B_online\":");
  Serial.print(sensorIsFresh(sensorB) ? "true" : "false");
  Serial.println("}");
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println();
  Serial.println("ESP-NOW Gateway - Board C");

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();

  // Use the same Wi-Fi channel as both sensors
  esp_err_t channelResult =
    esp_wifi_set_channel(
      WIFI_CHANNEL,
      WIFI_SECOND_CHAN_NONE
    );

  if (channelResult != ESP_OK) {
    Serial.println("ERROR: Could not set Wi-Fi channel.");
    return;
  }
    // Ask the radio which channel it is really on
  uint8_t actualChannel;
  wifi_second_chan_t secondChannel;
  esp_wifi_get_channel(&actualChannel, &secondChannel);
  Serial.printf("Operating channel: %u\n", actualChannel);

  Serial.print("Gateway MAC: ");
  Serial.println(WiFi.macAddress());

  if (esp_now_init() != ESP_OK) {
    Serial.println("ERROR: ESP-NOW initialisation failed.");
    return;
  }

  esp_now_register_recv_cb(onDataRecv);

    // Register Board A as a peer
  esp_now_peer_info_t peerA = {};
  memcpy(peerA.peer_addr, boardAMac, 6);
  peerA.channel = WIFI_CHANNEL;
  peerA.ifidx = WIFI_IF_STA;
  peerA.encrypt = false;

  if (esp_now_add_peer(&peerA) != ESP_OK) {
    Serial.println("ERROR: Could not add Board A.");
    return;
  }

  // Register Board B as a peer
  esp_now_peer_info_t peerB = {};
  memcpy(peerB.peer_addr, boardBMac, 6);
  peerB.channel = WIFI_CHANNEL;
  peerB.ifidx = WIFI_IF_STA;
  peerB.encrypt = false;

  if (esp_now_add_peer(&peerB) != ESP_OK) {
    Serial.println("ERROR: Could not add Board B.");
    return;
  }

  Serial.println("ESP-NOW initialised successfully.");
  Serial.println("Waiting for sensor readings...");
  Serial.println("----------------------------------");
}

void loop() {
    // Read commands arriving through USB Serial
  while (Serial.available() > 0) {

    char incomingChar = Serial.read();

    // A newline marks the end of a command
    if (incomingChar == '\n') {

      // Terminate the string
      serialBuffer[serialBufferIndex] = '\0';

      // Process the complete command
      if (serialBufferIndex > 0) {
        processSerialCommand();
      }

      // Reset the buffer for the next command
      serialBufferIndex = 0;
    }

    // Ignore carriage returns
    else if (incomingChar != '\r') {

      // Add character if there is room
      if (serialBufferIndex < sizeof(serialBuffer) - 1) {
        serialBuffer[serialBufferIndex++] = incomingChar;
      } else {
        Serial.println("ERROR: Serial command too long.");
        serialBufferIndex = 0;
      }
    }
  }
  
  if (newTempReceived) {

  newTempReceived = false;

  if (tempCommand.pair_id != PAIR_ID) {
    Serial.println("Packet ignored: incorrect pair ID.");
  }
  else {

    bool fromBoardA =
      memcmp(receivedMac, boardAMac, 6) == 0;

    // Update the reporting sensor's state
    SensorState* reportingSensor =
      fromBoardA ? &sensorA : &sensorB;

    reportingSensor->seen = true;
    reportingSensor->localAlarmActive =
      tempCommand.localAlarmActive;
    reportingSensor->lastSeenMs = millis();

    // Print the reading
    Serial.print("{\"sensor\":\"");
    Serial.print(fromBoardA ? "A" : "B");

    Serial.print("\",\"sequence\":");
    Serial.print(tempCommand.sequence);

    Serial.print(",\"temperature_c\":");
    Serial.print(tempCommand.temperature_c, 2);

    Serial.print(",\"local_alarm\":");
    Serial.print(tempCommand.localAlarmActive ? "true" : "false");

    Serial.print(",\"threshold\":");
    Serial.print(tempCommand.threshold, 2);
    Serial.print(",\"interval_s\":");
    Serial.print(tempCommand.interval_s);
    Serial.print(",\"indicator\":");
    Serial.print(tempCommand.indicatorOn ? "true" : "false");

    Serial.println("}");

    // Update collective alarm state
    updateCollectiveAlarm();

    reconcileSensor(fromBoardA ? 'A' : 'B', reportingSensor, tempCommand);

    // Forward any queued commands to this sensor
    forwardPendingCommand(receivedMac);
    forwardPendingIndicatorCommand(receivedMac);
    forwardPendingIntervalCommand(receivedMac);
  }
}
    // Process received acknowledgements
if (newAckReceived) {

  newAckReceived = false;

  bool fromBoardA =
    memcmp(ackSenderMac, boardAMac, 6) == 0;

  PendingCommand* thresholdPending =
    fromBoardA ? &pendingA : &pendingB;

  PendingIndicatorCommand* indicatorPending =
    fromBoardA ? &indicatorA : &indicatorB;

  if (receivedAck.type == PACKET_THRESHOLD_ACK) {

    if (!thresholdPending->pending ||
        receivedAck.command_id !=
        thresholdPending->command.command_id) {

      Serial.println("WARNING: Unexpected threshold acknowledgement.");
    }
    else {

      if (receivedAck.status == 1) {
        thresholdPending->pending = false;
}
      else {
        Serial.println("WARNING: Sensor rejected threshold command.");
}

            // JSON so Node-RED can route it to iot/sensors/ack
      Serial.print("{\"ack\":\"threshold\",\"sensor\":\"");
      Serial.print(fromBoardA ? "A" : "B");
      Serial.print("\",\"command_id\":");
      Serial.print(receivedAck.command_id);
      Serial.print(",\"status\":\"");
      Serial.print(receivedAck.status == 1 ? "applied" : "rejected");
      Serial.print("\",\"applied_threshold\":");
      Serial.print(receivedAck.applied_threshold, 2);
      Serial.println("}");
    }
  }

  else if (receivedAck.type == PACKET_INDICATOR_ACK) {

    if (!indicatorPending->pending ||
        receivedAck.command_id !=
        indicatorPending->command.command_id) {

      Serial.println("WARNING: Unexpected indicator acknowledgement.");
    }
    else {

     if (receivedAck.status == 1) {
        indicatorPending->pending = false;
}
    else {
        Serial.println("WARNING: Sensor rejected indicator command.");
}

      Serial.print("{\"ack\":\"indicator\",\"sensor\":\"");
      Serial.print(fromBoardA ? "A" : "B");
      Serial.print("\",\"command_id\":");
      Serial.print(receivedAck.command_id);
      Serial.print(",\"assigned\":");
      Serial.print(indicatorPending->command.assigned ? "true" : "false");
      Serial.println("}");
    }
  } else if (receivedAck.type == PACKET_INTERVAL_ACK) {

    PendingIntervalCommand* intervalPending =
      fromBoardA ? &intervalA : &intervalB;

    if (!intervalPending->pending ||
        receivedAck.command_id != intervalPending->command.command_id) {
      Serial.println("WARNING: Unexpected interval acknowledgement.");
    }
    else {
      intervalPending->pending = false;

      // Remember the new interval so the offline timeout follows it
      SensorState* s = fromBoardA ? &sensorA : &sensorB;
      s->intervalS = (uint32_t)receivedAck.applied_threshold;

      Serial.print("{\"ack\":\"interval\",\"sensor\":\"");
      Serial.print(fromBoardA ? "A" : "B");
      Serial.print("\",\"command_id\":");
      Serial.print(receivedAck.command_id);
      Serial.print(",\"status\":\"applied\",\"applied_interval_s\":");
      Serial.print(s->intervalS);
      Serial.println("}");
    }
  }

  else {
    Serial.println("WARNING: Unknown acknowledgement type.");
  }
}
  updateCollectiveAlarm();
  if (millis() - lastStatusMs >= STATUS_INTERVAL_MS) {
    lastStatusMs = millis();
    publishStatus();
  }
}