/* ==============================================================================
 * ESP32 Node Firmware — Mom & Dad Room Switchboard
 * Room ID: mom_dad (Floor: 1st Floor)
 *
 * Standardized 4-Relay + 4-Button Hardware:
 *   - Relay 1 (GPIO 33) <-> Button 1 (GPIO 23) : md2 (Smart Light / RGB)
 *   - Relay 2 (GPIO 25) <-> Button 2 (GPIO 22) : md4 (Master Bed Fan)
 *   - Relay 3 (GPIO 26) <-> Button 3 (GPIO 21) : md5 (Ambient Light)
 *   - Relay 4 (GPIO 27) <-> Button 4 (GPIO 19) : md6 (Room Chandelier)
 *
 * Physical Buttons:
 *   - Momentary push buttons wired between GPIO and GND (INPUT_PULLUP).
 *   - Toggles the corresponding relay on each button press (HIGH -> LOW,
 *     debounced) and ignores release (LOW -> HIGH), keeping physical buttons
 *     and web/RPi control cleanly in sync.
 *
 * MQTT Topics:
 *   - Subscribes to: home/nodes/mom_dad/set
 *   - Subscribes to: home/nodes/all/scene
 *   - Publishes to:  home/nodes/mom_dad/telemetry
 *   - Publishes to:  home/nodes/mom_dad/heartbeat
 * ==============================================================================
 */

#include <ArduinoJson.h>
#include <PubSubClient.h>
#include <WiFi.h>

// ==============================================================================
// 1. NETWORK & MQTT CONFIGURATION
// ==============================================================================
const char *WIFI_SSID = "Voldemort";
const char *WIFI_PASSWORD = "password";

const char *MQTT_SERVER = "192.168.137.185"; // Raspberry Pi Gateway IP
const int MQTT_PORT = 1883;                // Mosquitto Broker Port
const char *NODE_ID = "mom_dad";           // Node identifier matching Firebase

// MQTT Topic Definitions
const char *TOPIC_SET       = "home/nodes/mom_dad/set";
const char *TOPIC_SCENE     = "home/nodes/all/scene";
const char *TOPIC_TELEMETRY = "home/nodes/mom_dad/telemetry";
const char *TOPIC_HEARTBEAT = "home/nodes/mom_dad/heartbeat";

// ==============================================================================
// 2. HARDWARE PIN DEFINITIONS (4 Relays + 4 Buttons Only)
// ==============================================================================
#define PIN_RELAY_1 33 // md2: Smart Light
#define PIN_RELAY_2 25 // md4: Master Bed Fan
#define PIN_RELAY_3 26 // md5: Ambient Light
#define PIN_RELAY_4 27 // md6: Chandelier

#define PIN_BTN_1 23   // Toggle button for Relay 1 (md2)
#define PIN_BTN_2 22   // Toggle button for Relay 2 (md4)
#define PIN_BTN_3 21   // Toggle button for Relay 3 (md5)
#define PIN_BTN_4 19   // Toggle button for Relay 4 (md6)

const int RELAY_PINS[4]    = { PIN_RELAY_1, PIN_RELAY_2, PIN_RELAY_3, PIN_RELAY_4 };
const int BTN_PINS[4]      = { PIN_BTN_1,   PIN_BTN_2,   PIN_BTN_3,   PIN_BTN_4   };
const char *POINT_NAMES[4] = { "md2 Smart Light", "md4 Fan", "md5 Light", "md6 Chandelier" };

// Appliance States (index 0..3 -> md2, md4, md5, md6)
bool relayStates[4] = { false, false, false, false };
volatile bool telemetryDirty = false;
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

// Debounced Push-Button State Tracking
int stableBtnState[4]              = { HIGH, HIGH, HIGH, HIGH };
int lastRawBtnState[4]             = { HIGH, HIGH, HIGH, HIGH };
unsigned long lastDebounceTime[4]  = { 0, 0, 0, 0 };
const unsigned long PRESS_DEBOUNCE_MS   = 15; // Catch quick taps reliably
const unsigned long RELEASE_DEBOUNCE_MS = 35; // Cleanly re-arm after release bounce

// Timing Constants
unsigned long lastTelemetryMillis   = 0;
unsigned long lastHeartbeatMillis   = 0;
unsigned long lastWifiAttemptMillis = 0;
unsigned long lastMqttAttemptMillis = 0;
const unsigned long TELEMETRY_INTERVAL_MS    = 8000;
const unsigned long HEARTBEAT_INTERVAL_MS    = 2000;
const unsigned long WIFI_RETRY_INTERVAL_MS   = 10000;
const unsigned long MQTT_RETRY_INTERVAL_MS   = 5000;

WiFiClient espClient;
PubSubClient mqttClient(espClient);

// ==============================================================================
// 3. HARDWARE CONTROL HELPERS
// ==============================================================================

// Active-LOW relay actuation:
//   ON  -> LOW  (0V)
//   OFF -> HIGH (3.3V driven via OUTPUT)
#define RELAY_ON  LOW
#define RELAY_OFF HIGH

void setRelayState(int pin, bool state) {
  // Pre-load output level BEFORE pinMode(OUTPUT) to prevent boot LOW pulse
  digitalWrite(pin, state ? RELAY_ON : RELAY_OFF);
  pinMode(pin, OUTPUT);
}

void applyRelayStates() {
  for (int i = 0; i < 4; i++) {
    setRelayState(RELAY_PINS[i], relayStates[i]);
  }
}

void initPins() {
  for (int i = 0; i < 4; i++) {
    setRelayState(RELAY_PINS[i], false);
    pinMode(BTN_PINS[i], INPUT_PULLUP);
  }
  delay(5); // Let internal pull-ups charge any button wire capacitance before reading
  for (int i = 0; i < 4; i++) {
    int initialReading = digitalRead(BTN_PINS[i]);
    stableBtnState[i] = initialReading;
    lastRawBtnState[i] = initialReading;
  }
  applyRelayStates();
}

void printInitStatus() {
  for (int i = 0; i < 4; i++) {
    Serial.printf("[INIT] %s | Relay GPIO %d = OFF | Btn GPIO %d = %s\n",
                  POINT_NAMES[i], RELAY_PINS[i], BTN_PINS[i],
                  stableBtnState[i] == LOW ? "LOW" : "HIGH");
  }
}

// ==============================================================================
// 4. TELEMETRY & HEARTBEAT PUBLISHERS
// ==============================================================================

// Lightweight heartbeat — just proves the node is alive (2s interval)
void publishHeartbeat() {
  if (!mqttClient.connected()) return;

  JsonDocument doc;
  doc["node_id"] = NODE_ID;
  doc["ts_ms"]   = millis();
  doc["rssi"]    = WiFi.RSSI();

  char buffer[128];
  size_t n = serializeJson(doc, buffer);
  mqttClient.publish(TOPIC_HEARTBEAT, buffer, n);
  Serial.println("[MQTT HEARTBEAT] ♥ sent");
}

// Full telemetry — relay states (8s interval + immediate on change)
void publishTelemetry() {
  if (!mqttClient.connected()) return;

  bool s0, s1, s2, s3;
  portENTER_CRITICAL(&stateMux);
  s0 = relayStates[0];
  s1 = relayStates[1];
  s2 = relayStates[2];
  s3 = relayStates[3];
  portEXIT_CRITICAL(&stateMux);

  JsonDocument doc;
  doc["node_id"]  = NODE_ID;
  doc["room"]     = "Mom & Dad Room (1st Floor)";
  doc["mac"]      = WiFi.macAddress();
  doc["rssi"]     = WiFi.RSSI();
  doc["status"]   = "online";
  doc["uptime_s"] = millis() / 1000;

  doc["relays"]["md2_smart_light"] = s0;
  doc["relays"]["md4_fan"]         = s1;
  doc["relays"]["md5_light"]       = s2;
  doc["relays"]["md6_chandelier"]  = s3;

  char buffer[512];
  size_t n = serializeJson(doc, buffer);
  mqttClient.publish(TOPIC_TELEMETRY, buffer, n);
  Serial.print("[MQTT PUB] Telemetry sent: ");
  Serial.println(buffer);
}

// ==============================================================================
// 5. PHYSICAL PUSH-BUTTON HANDLER (Dedicated FreeRTOS Task — Zero Blocking)
// ==============================================================================
void checkButtons() {
  unsigned long now = millis();

  for (int i = 0; i < 4; i++) {
    int reading = digitalRead(BTN_PINS[i]);

    if (reading != lastRawBtnState[i]) {
      lastDebounceTime[i] = now;
      lastRawBtnState[i] = reading;
    }

    unsigned long requiredMs = (reading == LOW) ? PRESS_DEBOUNCE_MS : RELEASE_DEBOUNCE_MS;
    if ((now - lastDebounceTime[i]) >= requiredMs) {
      if (reading != stableBtnState[i]) {
        int prevState = stableBtnState[i];
        stableBtnState[i] = reading;

        // Momentary push button: toggle ONLY on press (HIGH -> LOW), ignore release
        if (prevState == HIGH && reading == LOW) {
          portENTER_CRITICAL(&stateMux);
          relayStates[i] = !relayStates[i];
          bool newState = relayStates[i];
          setRelayState(RELAY_PINS[i], newState);
          telemetryDirty = true;
          portEXIT_CRITICAL(&stateMux);

          Serial.printf("[BTN CLICK] Button %d (GPIO %d PRESSED) | %s -> Relay GPIO %d = %s\n",
                        i + 1, BTN_PINS[i],
                        POINT_NAMES[i], RELAY_PINS[i],
                        newState ? "ON (ACTIVE LOW)" : "OFF");
        }
      }
    }
  }
}

void buttonTask(void *pvParameters) {
  for (;;) {
    checkButtons();
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ==============================================================================
// 6. MQTT INCOMING COMMAND HANDLER
// ==============================================================================
void handleMqttMessage(char *topic, byte *payload, unsigned int length) {
  char message[512];
  if (length >= sizeof(message))
    length = sizeof(message) - 1;
  memcpy(message, payload, length);
  message[length] = '\0';

  Serial.printf("[MQTT RECV] Topic: %s | Payload: %s\n", topic, message);

  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, message);

  const char *sceneLog = nullptr;
  portENTER_CRITICAL(&stateMux);
  if (String(topic) == TOPIC_SCENE) {
    const char *scene = doc["name"] | message;
    if (strcmp(scene, "all_off") == 0) {
      for (int i = 0; i < 4; i++) relayStates[i] = false;
      sceneLog = ">> Scene Executed: ALL_OFF";
    } else if (strcmp(scene, "all_on") == 0) {
      for (int i = 0; i < 4; i++) relayStates[i] = true;
      sceneLog = ">> Scene Executed: ALL_ON";
    } else if (strcmp(scene, "night_mode") == 0) {
      relayStates[0] = true;  // md2: Smart Light ON
      relayStates[2] = false; // md5: Ambient Light OFF
      relayStates[3] = false; // md6: Chandelier OFF
      sceneLog = ">> Scene Executed: NIGHT_MODE";
    } else if (strcmp(scene, "eco_mode") == 0) {
      relayStates[0] = true;  // md2: Smart Light ON
      relayStates[1] = false; // md4: Fan OFF
      relayStates[2] = true;  // md5: Ambient Light ON
      relayStates[3] = false; // md6: Chandelier OFF
      sceneLog = ">> Scene Executed: ECO_MODE";
    }
  } else if (!error) {
    const char *nameStr = doc["name"] | "";
    if (doc["md2"].is<bool>() || strstr(nameStr, "SMART")) {
      relayStates[0] = doc["md2"].is<bool>() ? doc["md2"].as<bool>() : doc["state"].as<bool>();
    }
    if (doc["md4"].is<bool>() || strstr(nameStr, "FAN")) {
      relayStates[1] = doc["md4"].is<bool>() ? doc["md4"].as<bool>() : doc["state"].as<bool>();
    }
    if (doc["md5"].is<bool>() || (strstr(nameStr, "LIGHT") && !strstr(nameStr, "SMART"))) {
      relayStates[2] = doc["md5"].is<bool>() ? doc["md5"].as<bool>() : doc["state"].as<bool>();
    }
    if (doc["md6"].is<bool>() || strstr(nameStr, "CHANDELIER")) {
      relayStates[3] = doc["md6"].is<bool>() ? doc["md6"].as<bool>() : doc["state"].as<bool>();
    }
  }

  applyRelayStates();
  portEXIT_CRITICAL(&stateMux);

  if (sceneLog != nullptr) {
    Serial.println(sceneLog);
  }
  publishTelemetry();
}

// ==============================================================================
// 7. NON-BLOCKING WI-FI & MQTT CONNECTION MANAGERS
// ==============================================================================
void startWiFi() {
  Serial.printf("\n[Wi-Fi] Connecting to: %s\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiAttemptMillis = millis();
}

void maintainConnections() {
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastWifiAttemptMillis >= WIFI_RETRY_INTERVAL_MS) {
      lastWifiAttemptMillis = now;
      Serial.println("[Wi-Fi] Reconnecting...");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    return;
  }

  if (!mqttClient.connected()) {
    if (now - lastMqttAttemptMillis >= MQTT_RETRY_INTERVAL_MS) {
      lastMqttAttemptMillis = now;
      Serial.print("[MQTT] Connecting to RPi Broker...");
      String clientId = String("ESP32_") + NODE_ID + "_" + String(random(0xffff), HEX);
      if (mqttClient.connect(clientId.c_str())) {
        Serial.println(" Connected!");
        mqttClient.subscribe(TOPIC_SET);
        mqttClient.subscribe(TOPIC_SCENE);
        publishTelemetry();
      } else {
        Serial.printf(" Failed (rc=%d). Will retry in 5s...\n", mqttClient.state());
      }
    }
  }
}

// ==============================================================================
// 8. SETUP & MAIN LOOP
// ==============================================================================
void setup() {
  // Initialize relays OFF immediately before Serial/delays to minimize boot flicker
  initPins();

  Serial.begin(115200);
  delay(500);
  Serial.println("\n=============================================");
  Serial.println("  ⚡ ELECTROFIC — ESP32 MOM & DAD ROOM NODE  ");
  Serial.println("=============================================");
  printInitStatus();

  // Dedicated FreeRTOS task polls buttons every 5ms so Wi-Fi/MQTT never blocks them
  xTaskCreatePinnedToCore(buttonTask, "ButtonTask", 4096, NULL, 2, NULL, 1);

  startWiFi();
  delay(50);
  portENTER_CRITICAL(&stateMux);
  applyRelayStates();
  portEXIT_CRITICAL(&stateMux);

  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setCallback(handleMqttMessage);
  mqttClient.setBufferSize(512);
  mqttClient.setSocketTimeout(2);
}

void loop() {
  maintainConnections();
  if (mqttClient.connected()) {
    mqttClient.loop();

    bool shouldPublish = false;
    portENTER_CRITICAL(&stateMux);
    if (telemetryDirty) {
      telemetryDirty = false;
      shouldPublish = true;
    }
    portEXIT_CRITICAL(&stateMux);

    if (shouldPublish) {
      publishTelemetry();
    }

    unsigned long currentMillis = millis();

    if (currentMillis - lastHeartbeatMillis >= HEARTBEAT_INTERVAL_MS) {
      lastHeartbeatMillis = currentMillis;
      publishHeartbeat();
    }

    if (currentMillis - lastTelemetryMillis >= TELEMETRY_INTERVAL_MS) {
      lastTelemetryMillis = currentMillis;
      publishTelemetry();
    }
  }
}
