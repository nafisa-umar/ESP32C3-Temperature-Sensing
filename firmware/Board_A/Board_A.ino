
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <string.h>

// Board C gateway
uint8_t gatewayAddress[] = {
  0xE0, 0x72, 0xA1, 0x23, 0x5A, 0x8C
};

const uint32_t PAIR_ID = 0xB31A2026;       // shared between all boards
const int WIFI_CHANNEL = 1;

#define LED_PIN 8
#define LED_ON_TIME_MS 100
// 0 = duty-cycled (normal), 1 = always-awake baseline for energy comparison
#define ALWAYS_AWAKE 0

#define PACKET_THRESHOLD_COMMAND 1
#define PACKET_INDICATOR_COMMAND 2
#define PACKET_INTERVAL_COMMAND 3

#define PACKET_THRESHOLD_ACK 4
#define PACKET_INDICATOR_ACK 5
#define PACKET_INTERVAL_ACK 6

// Retain these values across deep sleep
RTC_DATA_ATTR uint32_t sequenceNumber = 0;
RTC_DATA_ATTR float temperatureThreshold = 35.0;
RTC_DATA_ATTR bool localAlarmActive = false;
RTC_DATA_ATTR uint64_t sampleIntervalUs = 5000000ULL;  // 5 s default, changeable

const float ALARM_HYSTERESIS = 1.0;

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


volatile bool sendComplete = false;     //flag
volatile esp_now_send_status_t sendStatus;

volatile bool thresholdCommandReceived = false;    //flag
ThresholdCommandPacket receivedThresholdCommand;


volatile bool indicatorCommandReceived = false;      // flag
IndicatorCommandPacket receivedIndicatorCommand;

volatile bool intervalCommandReceived = false;      //flag
IntervalCommandPacket receivedIntervalCommand; 

bool indicatorAssigned = false;
uint64_t lastSampleCycleStart = 0;
uint64_t nextSampleTime = 0;

const uint32_t COMMAND_WINDOW_MS = 700;

void onDataSent(
  const wifi_tx_info_t *tx_info,
  esp_now_send_status_t status
) {
  sendStatus = status;
  sendComplete = true;
}

void onDataRecv(
  const esp_now_recv_info_t *info,
  const uint8_t *data,
  int len
) {
  // Check that the packet contains at least the common header
  if (len < 9) {
    return;
  }

  // Read the packet type from the common header
  uint8_t packetType;
  memcpy(&packetType, data + 8, sizeof(packetType));

  // Process indicator command
  if (packetType == PACKET_INDICATOR_COMMAND) {

    if (len != sizeof(IndicatorCommandPacket)) {
      return;
    }

    IndicatorCommandPacket indicator;
    memcpy(&indicator, data, sizeof(indicator));

    if (indicator.pair_id != PAIR_ID) {
      return;
    }

    memcpy(
      &receivedIndicatorCommand,
      &indicator,
      sizeof(indicator)
    );

    indicatorCommandReceived = true;
    return;
  }

    // Process sampling-interval command
  if (packetType == PACKET_INTERVAL_COMMAND) {
    if (len != sizeof(IntervalCommandPacket)) return;

    IntervalCommandPacket interval;
    memcpy(&interval, data, sizeof(interval));

    if (interval.pair_id != PAIR_ID) return;
    if (interval.interval_s < 2 || interval.interval_s > 60) return;

    memcpy(&receivedIntervalCommand, &interval, sizeof(interval));
    intervalCommandReceived = true;
    return;
  }

  // Process threshold command
  if (packetType == PACKET_THRESHOLD_COMMAND) {

    if (len != sizeof(ThresholdCommandPacket)) {
      return;
    }

    ThresholdCommandPacket threshold;
    memcpy(&threshold, data, sizeof(threshold));

    if (threshold.pair_id != PAIR_ID) {
      return;
    }

    if (threshold.new_threshold < -30.0 ||
        threshold.new_threshold > 100.0) {
      return;
    }

    memcpy(
      &receivedThresholdCommand,
      &threshold,
      sizeof(threshold)
    );

    thresholdCommandReceived = true;
  }
}

void processThresholdCommand() {
  if (!thresholdCommandReceived) {
    return;
  }

  thresholdCommandReceived = false;

  temperatureThreshold = receivedThresholdCommand.new_threshold;

  Serial.print("Threshold applied: ");
  Serial.println(temperatureThreshold, 2);

  AckPacket ack;

  ack.pair_id = PAIR_ID;
  ack.command_id = receivedThresholdCommand.command_id;
  ack.type = PACKET_THRESHOLD_ACK;
  ack.applied_threshold = temperatureThreshold;
  ack.status = 1;

  sendComplete = false;
  esp_err_t result = esp_now_send(
    gatewayAddress,
    (uint8_t*)&ack,
    sizeof(ack)
  );

  

  if (result == ESP_OK) {
  uint64_t waitStart = esp_timer_get_time();

  while (!sendComplete &&
         (esp_timer_get_time() - waitStart < 200000)) {
    delay(1);
  }

  if (sendComplete &&
      sendStatus == ESP_NOW_SEND_SUCCESS) {
    Serial.println("Acknowledgement transmission successful.");
  } else {
    Serial.println("WARNING: Acknowledgement not confirmed.");
  }
} else {
  Serial.println("ERROR: Could not submit acknowledgement.");
}
}

void processIndicatorCommand() {

  if (!indicatorCommandReceived) {
    return;
  }

  indicatorCommandReceived = false;

  indicatorAssigned = receivedIndicatorCommand.assigned;

  Serial.print("Indicator assignment: ");
  Serial.println(indicatorAssigned ? "ASSIGNED" : "REVOKED");

  AckPacket ack;

  ack.pair_id = PAIR_ID;
  ack.command_id = receivedIndicatorCommand.command_id;
  ack.type = PACKET_INDICATOR_ACK;
  ack.status = 1;
  ack.applied_threshold = temperatureThreshold;

  sendComplete = false;
  esp_err_t result = esp_now_send(
    gatewayAddress,
    (uint8_t*)&ack,
    sizeof(ack)
  );

  if (result == ESP_OK) {

    uint64_t waitStart = esp_timer_get_time();

    while (!sendComplete &&
           (esp_timer_get_time() - waitStart < 200000)) {
      delay(1);
    }

    if (sendComplete &&
        sendStatus == ESP_NOW_SEND_SUCCESS) {
      Serial.println("Indicator acknowledgement transmission successful.");
    } else {
      Serial.println("WARNING: Indicator acknowledgement not confirmed.");
    }

  } else {
    Serial.println("ERROR: Could not submit indicator acknowledgement.");
  }
}

void processIntervalCommand() {
  if (!intervalCommandReceived) return;
  intervalCommandReceived = false;

  sampleIntervalUs = (uint64_t)receivedIntervalCommand.interval_s * 1000000ULL;
  Serial.printf("Sampling interval applied: %lu s\n",
                (unsigned long)receivedIntervalCommand.interval_s);

  AckPacket ack;
  ack.pair_id = PAIR_ID;
  ack.command_id = receivedIntervalCommand.command_id;
  ack.type = PACKET_INTERVAL_ACK;
  ack.status = 1;
  // The ack's number field is reused to carry the applied interval
  ack.applied_threshold = (float)receivedIntervalCommand.interval_s;

  sendComplete = false;   // reset BEFORE sending, so we can't miss the callback
  if (esp_now_send(gatewayAddress, (uint8_t*)&ack, sizeof(ack)) == ESP_OK) {
    uint64_t waitStart = esp_timer_get_time();
    while (!sendComplete && esp_timer_get_time() - waitStart < 200000) {
      delay(1);
    }
  }

  if (sendComplete && sendStatus == ESP_NOW_SEND_SUCCESS) {
    Serial.println("Interval acknowledgement sent.");
  } else {
    Serial.println("WARNING: Interval acknowledgement not confirmed.");
  }
}

void checkLocalAlarm(float temperature) {

  if (!localAlarmActive &&
      temperature > temperatureThreshold) {

    localAlarmActive = true;

    Serial.println("ALARM ACTIVATED");
  }

  else if (localAlarmActive &&
           temperature <= temperatureThreshold - ALARM_HYSTERESIS) {

    localAlarmActive = false;

    Serial.println("ALARM CLEARED");
  }

  Serial.print("Local alarm state: ");
  Serial.println(localAlarmActive ? "ACTIVE" : "CLEAR");
}

void enterSleep(uint64_t cycleStart) {

  // safety check
  uint64_t elapsed = esp_timer_get_time() - cycleStart;

 if (elapsed >= sampleIntervalUs) {
  Serial.println("Active cycle exceeded the sampling interval.");
  Serial.println("Restarting cycle without additional sleep.");

  esp_sleep_enable_timer_wakeup(1000);
  esp_deep_sleep_start();
}
  //end of safety check
  
  uint64_t remaining = sampleIntervalUs - elapsed;

  
  Serial.printf("TIMING active_ms=%llu sleep_ms=%llu\n",
                elapsed / 1000, remaining / 1000);

  if (Serial) {      // only when a monitor is open
    Serial.flush();
    delay(50);       // let USB send the text before sleep cuts it off
  }

  esp_sleep_enable_timer_wakeup(remaining);
  esp_deep_sleep_start();
}

void takeAndSendReading(bool blinkLED) {

  NodeReport temp;

  temp.pair_id = PAIR_ID;
  temp.sequence = sequenceNumber++;
  temp.temperature_c = temperatureRead();

  checkLocalAlarm(temp.temperature_c);
  temp.localAlarmActive = localAlarmActive;
  temp.threshold = temperatureThreshold;
  temp.interval_s = (uint8_t)(sampleIntervalUs / 1000000ULL);
  temp.indicatorOn = indicatorAssigned;

  if (blinkLED && !indicatorAssigned) {
    digitalWrite(LED_PIN, LOW);
    delay(LED_ON_TIME_MS);
    digitalWrite(LED_PIN, HIGH);
  } else if (indicatorAssigned) {
    digitalWrite(LED_PIN, LOW);
  }

  sendComplete = false;

  esp_err_t result = esp_now_send(
    gatewayAddress,
    (uint8_t*)&temp,
    sizeof(temp)
  );

  Serial.print("Sequence: ");
  Serial.println(temp.sequence);

  Serial.print("Temperature: ");
  Serial.println(temp.temperature_c, 2);

  Serial.print("Local alarm: ");
  Serial.println(localAlarmActive ? "ACTIVE" : "CLEAR");

  if (result == ESP_OK) {

    uint64_t waitStart = esp_timer_get_time();

    while (!sendComplete &&
           (esp_timer_get_time() - waitStart < 200000)) {
      delay(1);
    }

    if (sendComplete && sendStatus == ESP_NOW_SEND_SUCCESS) {
      Serial.println("ESP-NOW transmission successful.");
    } else if (!sendComplete) {
      Serial.println("WARNING: no send result within 200 ms.");
    } else {
      Serial.println("WARNING: Board C did not acknowledge (FAIL).");
    }

  } else {
    Serial.print("ESP-NOW send failed: ");
    Serial.println(result);
  }
}

void setup() {
  uint64_t cycleStart = esp_timer_get_time();

  Serial.begin(115200);

  Serial.setTxTimeoutMs(0);

  Serial.println();
  Serial.println("Serial connection established.");

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH); // Active-LOW: LED off

  Serial.println();
  Serial.println("Board A Duty Cycle Test");

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();

  esp_err_t result =
    esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);

  if (result != ESP_OK) {
    Serial.println("ERROR: Could not set Wi-Fi channel.");
    enterSleep(cycleStart);
  }

    // Ask the radio which channel it is really on
  uint8_t actualChannel;
  wifi_second_chan_t secondChannel;
  esp_wifi_get_channel(&actualChannel, &secondChannel);
  Serial.printf("Operating channel: %u\n", actualChannel);

  if (esp_now_init() != ESP_OK) {
    Serial.println("ERROR: ESP-NOW initialisation failed.");
    enterSleep(cycleStart);
  }

  esp_now_register_send_cb(onDataSent);
  esp_now_register_recv_cb(onDataRecv);

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, gatewayAddress, 6);
  peerInfo.channel = WIFI_CHANNEL;
  peerInfo.ifidx = WIFI_IF_STA;
  peerInfo.encrypt = false;

  if (esp_now_add_peer(&peerInfo) != ESP_OK) {
    Serial.println("ERROR: Could not add gateway.");
    enterSleep(cycleStart);
  }

  takeAndSendReading(true);

  Serial.print("Threshold retained: ");
  Serial.println(temperatureThreshold, 2);
  Serial.printf("Interval retained: %llu s\n", sampleIntervalUs / 1000000ULL);

    Serial.println("Waiting for pending commands...");

  uint32_t commandWaitStart = millis();

  while (millis() - commandWaitStart < COMMAND_WINDOW_MS) {

    if (thresholdCommandReceived) {
      processThresholdCommand();
    }

    if (indicatorCommandReceived) {
      processIndicatorCommand();
    }

    if (intervalCommandReceived) {
      processIntervalCommand();
    }

    delay(1);
  }

  // Catch a command that arrived in the last moment of the window
  if (thresholdCommandReceived) processThresholdCommand();
  if (indicatorCommandReceived) processIndicatorCommand();
  if (intervalCommandReceived)  processIntervalCommand();

  // Establish the next sampling deadline
  
  lastSampleCycleStart = cycleStart;
  nextSampleTime = cycleStart + sampleIntervalUs;

  // Stay awake if selected as the alarm indicator
    // Stay awake if this node is the indicator, or in baseline mode
  if (indicatorAssigned || ALWAYS_AWAKE) {
    if (indicatorAssigned) {
      digitalWrite(LED_PIN, LOW);
    }
    Serial.println(ALWAYS_AWAKE ? "Baseline mode: staying awake."
                                : "Indicator active. Remaining awake.");
    return;
  }

  enterSleep(cycleStart);
}


void loop() {

  // Handle commands while awake
  if (thresholdCommandReceived) processThresholdCommand();
  if (indicatorCommandReceived) processIndicatorCommand();
  if (intervalCommandReceived)  processIntervalCommand();

  // LED follows the indicator role (normal 100 ms blinks happen in takeAndSendReading)
  digitalWrite(LED_PIN, indicatorAssigned ? LOW : HIGH);

  // Duty-cycled mode only: a revoked indicator goes back to deep sleep
  if (!ALWAYS_AWAKE && !indicatorAssigned) {
    Serial.println("Indicator revoked. Returning to duty cycling.");
    enterSleep(lastSampleCycleStart);
  }

  // Take the next reading on schedule
  uint64_t now = esp_timer_get_time();

  if (now >= nextSampleTime) {
    lastSampleCycleStart = nextSampleTime;
    takeAndSendReading(true);   // blinks, unless this node is the indicator (then LED stays on)
    nextSampleTime += sampleIntervalUs;
  }

  delay(1);
}