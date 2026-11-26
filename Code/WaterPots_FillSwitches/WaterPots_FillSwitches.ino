/*
 * ============================================
 * ALCHEMY ESCAPE ROOM - WATER FOUNTAIN POTS
 * ESP32-S3 + 3 Fill Switches (to GND)
 * Compliant with WatchTower Coding Standards v2025-12-21
 * ============================================
 *
 * Each switch closes to GND when its pot is empty.
 * Wired with INPUT_PULLUP — LOW = empty, HIGH = filled.
 *
 * MQTT TOPICS:
 *   Subscribe: MermaidsTale/WaterFountain/command
 *   Publish:   MermaidsTale/WaterFountain/command   (PONG, STATUS, OK responses)
 *   Publish:   MermaidsTale/WaterFountain/status    (ONLINE, HEARTBEAT)
 *   Publish:   MermaidsTale/WaterFountain/log       (debug output)
 *   Publish:   MermaidsTale/WaterFountain/Pot1      (filled / empty, retained)
 *   Publish:   MermaidsTale/WaterFountain/Pot2      (filled / empty, retained)
 *   Publish:   MermaidsTale/WaterFountain/Pot3      (filled / empty, retained)
 *   Publish:   MermaidsTale/WaterFountain/PotsFilled (true / false, retained)
 *
 * v1.1.0: mandatory ArduinoOTA (hostname WaterFountain, port 3232,
 * password = Wi-Fi) - every update is wireless.
 * v1.1.0-v1.4.1 also drove a WS2812B light strip (via an Arduino Nano).
 * v1.5.0 (owner 2026-11-05): lights dropped - ALL LED / Nano code and the
 * LIGHTS_* commands removed. Sensors + MQTT + OTA only.
 * v1.6.0 (owner 2026-11-26): lights are back, simpler. WS2811 IP68 bulb
 * string, data straight from the S3 on GPIO39. One bulb per pot:
 * bulb #10 = Pot1, #20 = Pot2, #30 = Pot3 (counted from the first bulb).
 * Bulb ON while its pot is filled, OFF while empty. Everything else dark.
 *   LIGHTS_TEST -> whole string flashes red/green/blue/white for 30 s
 *   LIGHTS_AUTO -> stop the test early, back to pot bulbs
 * The same flash runs once at power-up (before Wi-Fi) as a wiring check.
 * No new MQTT topics - both commands ride the existing /command topic.
 * ============================================
 */

#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <stdarg.h>
#include <ArduinoOTA.h>
#include <FastLED.h>
// Forward decl so Arduino auto-prototypes compile
struct Pot;

#define VERSION    "1.6.0"
#define GAME_NAME  "MermaidsTale"
#define PROP_NAME  "WaterFountain"

// ── Network ────────────────────────────────────────────────────────────────
const char* WIFI_SSID     = "AlchemyGuest";
const char* WIFI_PASSWORD = "VoodooVacation5601";
const char* MQTT_SERVER   = "10.1.10.115";
const int   MQTT_PORT     = 1883;

// ── MQTT Topics ────────────────────────────────────────────────────────────
#define MQTT_TOPIC_COMMAND      "MermaidsTale/WaterFountain/command"
#define MQTT_TOPIC_STATUS       "MermaidsTale/WaterFountain/status"
#define MQTT_TOPIC_LOG          "MermaidsTale/WaterFountain/log"
#define MQTT_TOPIC_POT1         "MermaidsTale/WaterFountain/Pot1"
#define MQTT_TOPIC_POT2         "MermaidsTale/WaterFountain/Pot2"
#define MQTT_TOPIC_POT3         "MermaidsTale/WaterFountain/Pot3"
#define MQTT_TOPIC_POTS_FILLED  "MermaidsTale/WaterFountain/PotsFilled"

// ── Pins (ESP32-S3, non-strapping with working pullups) ────────────────────
const int PIN_POT1 = 4;
const int PIN_POT2 = 5;
const int PIN_POT3 = 6;

// ── Timing ─────────────────────────────────────────────────────────────────
const unsigned long DEBOUNCE_MS             = 50;
const unsigned long HEARTBEAT_INTERVAL      = 300000;   // 5 min
const unsigned long MQTT_RECONNECT_INTERVAL = 5000;

// ── Lights (WS2811 IP68 bulb string) ───────────────────────────────────────
#define LED_DATA_PIN   39            // free, non-strapping pin (same one the old strip used)
#define LED_COUNT      50            // string length; extra is harmless, must be >= 30
#define LED_ORDER      RGB           // WS2811 bulbs are usually RGB. If LIGHTS_TEST shows
                                     // green first instead of red, change this to GRB.
#define LED_BRIGHTNESS 255
// Bulb for each pot, counted from 1 at the controller end of the string.
const int POT_BULB[3] = { 10, 20, 30 };
const CRGB POT_ON_COLOR = CRGB(255, 90, 0);    // orange (owner's earlier pick for "filled")

const unsigned long LIGHTS_TEST_STEP_MS  = 400;     // each flash colour
const unsigned long LIGHTS_TEST_TOTAL_MS = 30000;   // LIGHTS_TEST run time
const unsigned long LIGHTS_REFRESH_MS    = 1000;    // repaint so a glitched bulb self-heals

CRGB leds[LED_COUNT];
bool lightsTesting = false;
unsigned long lightsTestStart = 0;
int lightsTestStep = -1;
unsigned long lastLightsRefresh = 0;

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

struct Pot {
  int pin;
  const char* topic;
  const char* name;
  bool filled;            // debounced state (true = HIGH = filled)
  bool lastRawFilled;
  unsigned long lastChangeMs;
};

Pot pots[3] = {
  { PIN_POT1, MQTT_TOPIC_POT1, "Waterpot 1", false, false, 0 },
  { PIN_POT2, MQTT_TOPIC_POT2, "Waterpot 2", false, false, 0 },
  { PIN_POT3, MQTT_TOPIC_POT3, "Waterpot 3", false, false, 0 },
};

bool allPotsFilledLast = false;

unsigned long lastHeartbeat = 0;
unsigned long lastMqttReconnect = 0;

// ── Logging helper (publishes to /log + Serial) ────────────────────────────
void mqttLogf(const char* format, ...) {
  char buffer[256];
  va_list args;
  va_start(args, format);
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  Serial.println(buffer);
  if (mqttClient.connected()) {
    mqttClient.publish(MQTT_TOPIC_LOG, buffer);
  }
}

// ── Lights ─────────────────────────────────────────────────────────────────
// Normal mode: only the three pot bulbs, each lit while its pot is filled.
void showPotLights() {
  fill_solid(leds, LED_COUNT, CRGB::Black);
  for (int i = 0; i < 3; i++) {
    int idx = POT_BULB[i] - 1;                 // bulb #10 -> index 9
    if (idx >= 0 && idx < LED_COUNT && pots[i].filled) leds[idx] = POT_ON_COLOR;
  }
  FastLED.show();
  lastLightsRefresh = millis();
}

void paintTestStep(int step) {
  static const CRGB colors[4] = { CRGB::Red, CRGB::Green, CRGB::Blue, CRGB::White };
  fill_solid(leds, LED_COUNT, colors[step % 4]);
  FastLED.show();
}

void startLightsTest() {
  lightsTesting = true;
  lightsTestStart = millis();
  lightsTestStep = -1;
}

void stopLightsTest() {
  lightsTesting = false;
  showPotLights();
}

// Called every loop: runs the flash test, or keeps the pot bulbs fresh.
void updateLights() {
  unsigned long now = millis();
  if (lightsTesting) {
    unsigned long elapsed = now - lightsTestStart;
    if (elapsed >= LIGHTS_TEST_TOTAL_MS) {
      stopLightsTest();
      mqttLogf("[LIGHTS] test done -> back to pot bulbs");
      return;
    }
    int step = (int)(elapsed / LIGHTS_TEST_STEP_MS);
    if (step != lightsTestStep) {
      lightsTestStep = step;
      paintTestStep(step);
    }
    return;
  }
  if (now - lastLightsRefresh >= LIGHTS_REFRESH_MS) showPotLights();
}

// ── Per-pot publish ────────────────────────────────────────────────────────
// Asymmetric payload per spec:
//   filled -> "Waterpot N= filled"   (carries pot identity)
//   empty  -> "empty"                (bare word, identity comes from topic)
static void formatPotPayload(const Pot& p, char* buf, size_t len) {
  if (p.filled) {
    snprintf(buf, len, "%s= filled", p.name);
  } else {
    snprintf(buf, len, "empty");
  }
}

void publishPot(const Pot& p) {
  char payload[32];
  formatPotPayload(p, payload, sizeof(payload));
  mqttLogf("[POT] %s = %s", p.name, p.filled ? "filled" : "empty");
  if (mqttClient.connected()) {
    mqttClient.publish(p.topic, payload, true);   // retained
  }
}

void publishPotsFilled(bool all) {
  const char* payload = all ? "true" : "false";
  mqttLogf("[ALL] PotsFilled=%s", payload);
  if (mqttClient.connected()) {
    mqttClient.publish(MQTT_TOPIC_POTS_FILLED, payload, true);  // retained
  }
}

// ── Puzzle reset (re-read switches, republish current state) ───────────────
void puzzleReset() {
  for (int i = 0; i < 3; i++) {
    Pot& p = pots[i];
    bool rawFilled = (digitalRead(p.pin) == HIGH);
    p.filled = rawFilled;
    p.lastRawFilled = rawFilled;
    p.lastChangeMs = millis();
    publishPot(p);
  }
  allPotsFilledLast = pots[0].filled && pots[1].filled && pots[2].filled;
  publishPotsFilled(allPotsFilledLast);
  if (!lightsTesting) showPotLights();
}

// ── MQTT callback (CRITICAL: copy topic FIRST per WatchTower spec) ─────────
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  // Copy topic to local buffer FIRST to prevent stack corruption
  char topicBuf[128];
  strncpy(topicBuf, topic, sizeof(topicBuf) - 1);
  topicBuf[sizeof(topicBuf) - 1] = '\0';

  // Now safe to declare other locals
  char message[128];
  if (length >= sizeof(message)) length = sizeof(message) - 1;
  memcpy(message, payload, length);
  message[length] = '\0';

  // Trim whitespace
  char* msg = message;
  while (*msg == ' ' || *msg == '\t' || *msg == '\r' || *msg == '\n') msg++;
  char* end = msg + strlen(msg) - 1;
  while (end > msg && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) {
    *end = '\0';
    end--;
  }

  Serial.printf("[MQTT] Received on %s: %s\n", topicBuf, msg);

  if (strcmp(topicBuf, MQTT_TOPIC_COMMAND) != 0) return;

  // PING → PONG
  if (strcmp(msg, "PING") == 0) {
    mqttClient.publish(MQTT_TOPIC_COMMAND, "PONG");
    Serial.println("[MQTT] PING -> PONG");
    return;
  }

  // STATUS → current state report (state, uptime, RSSI, version + pot detail)
  if (strcmp(msg, "STATUS") == 0) {
    char buf[192];
    const char* state = allPotsFilledLast ? "ALL_FILLED" : "WAITING";
    snprintf(buf, sizeof(buf),
             "STATUS:%s:UP%lus:RSSI%d:v%s:IP:%s:OTA:3232:Pot1=%s:Pot2=%s:Pot3=%s",
             state, millis() / 1000, WiFi.RSSI(), VERSION, WiFi.localIP().toString().c_str(),
             pots[0].filled ? "filled" : "empty",
             pots[1].filled ? "filled" : "empty",
             pots[2].filled ? "filled" : "empty");
    mqttClient.publish(MQTT_TOPIC_COMMAND, buf);
    Serial.printf("[MQTT] STATUS -> %s\n", buf);
    return;
  }

  // RESET → reboot
  if (strcmp(msg, "RESET") == 0 || strcmp(msg, "REBOOT") == 0 || strcmp(msg, "RESTART") == 0) {
    mqttClient.publish(MQTT_TOPIC_COMMAND, "OK");
    Serial.println("[MQTT] RESET -> Rebooting...");
    delay(200);
    ESP.restart();
    return;
  }

  // PUZZLE_RESET → re-read switches, no reboot
  if (strcmp(msg, "PUZZLE_RESET") == 0) {
    puzzleReset();
    mqttClient.publish(MQTT_TOPIC_COMMAND, "OK");
    Serial.println("[MQTT] PUZZLE_RESET -> OK");
    return;
  }

  // LIGHTS_TEST: whole string flashes red/green/blue/white for 30 s
  if (strcmp(msg, "LIGHTS_TEST") == 0) {
    startLightsTest();
    mqttClient.publish(MQTT_TOPIC_COMMAND, "OK");
    mqttLogf("[LIGHTS] test started (30 s, all %d bulbs, GPIO%d)", LED_COUNT, LED_DATA_PIN);
    return;
  }

  // LIGHTS_AUTO: stop the test, back to pot bulbs
  if (strcmp(msg, "LIGHTS_AUTO") == 0) {
    stopLightsTest();
    mqttClient.publish(MQTT_TOPIC_COMMAND, "OK");
    mqttLogf("[LIGHTS] back to pot bulbs");
    return;
  }

  Serial.printf("[MQTT] Unknown command: %s\n", msg);
}

// ── WiFi ───────────────────────────────────────────────────────────────────
void setup_wifi() {
  Serial.printf("[WIFI] Connecting to %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.printf("\n[WIFI] Connected, IP=%s\n", WiFi.localIP().toString().c_str());
}

// ── MQTT reconnect ─────────────────────────────────────────────────────────
void mqtt_reconnect() {
  if (mqttClient.connected()) return;
  unsigned long now = millis();
  if (now - lastMqttReconnect < MQTT_RECONNECT_INTERVAL) return;
  lastMqttReconnect = now;

  String clientId = PROP_NAME;
  clientId += "_";
  clientId += String(random(0xffff), HEX);

  Serial.printf("[MQTT] Connecting as %s...", clientId.c_str());
  if (mqttClient.connect(clientId.c_str())) {
    Serial.println(" connected");
    mqttClient.subscribe(MQTT_TOPIC_COMMAND);
    mqttClient.publish(MQTT_TOPIC_STATUS, "ONLINE");
    mqttLogf("%s v%s online at IP %s (OTA :3232)", PROP_NAME, VERSION,
             WiFi.localIP().toString().c_str());
    // Republish current pot state on reconnect
    for (int i = 0; i < 3; i++) {
      char payload[32];
      formatPotPayload(pots[i], payload, sizeof(payload));
      mqttClient.publish(pots[i].topic, payload, true);
    }
    mqttClient.publish(MQTT_TOPIC_POTS_FILLED, allPotsFilledLast ? "true" : "false", true);
  } else {
    Serial.printf(" failed rc=%d\n", mqttClient.state());
  }
}

// ── Read switches with debounce ────────────────────────────────────────────
void readPots() {
  unsigned long now = millis();
  for (int i = 0; i < 3; i++) {
    Pot& p = pots[i];
    bool rawFilled = (digitalRead(p.pin) == HIGH);

    if (rawFilled != p.lastRawFilled) {
      p.lastChangeMs = now;
      p.lastRawFilled = rawFilled;
    }

    if ((now - p.lastChangeMs) >= DEBOUNCE_MS && rawFilled != p.filled) {
      p.filled = rawFilled;
      publishPot(p);
      if (!lightsTesting) showPotLights();   // bulb follows its pot right away
    }
  }

  bool allFilled = pots[0].filled && pots[1].filled && pots[2].filled;
  if (allFilled != allPotsFilledLast) {
    allPotsFilledLast = allFilled;
    publishPotsFilled(allFilled);
  }
}

// ── Heartbeat ──────────────────────────────────────────────────────────────
void send_heartbeat() {
  unsigned long now = millis();
  if (now - lastHeartbeat < HEARTBEAT_INTERVAL) return;
  lastHeartbeat = now;
  if (!mqttClient.connected()) return;

  char buf[160];
  const char* state = allPotsFilledLast ? "ALL_FILLED" : "WAITING";
  snprintf(buf, sizeof(buf),
           "HEARTBEAT:%s:UP%lus:RSSI%d",
           state, now / 1000, WiFi.RSSI());
  mqttClient.publish(MQTT_TOPIC_STATUS, buf);
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.printf("\n=== %s v%s — Fill Switches ===\n", PROP_NAME, VERSION);

  pinMode(PIN_POT1, INPUT_PULLUP);
  pinMode(PIN_POT2, INPUT_PULLUP);
  pinMode(PIN_POT3, INPUT_PULLUP);

  // Seed initial state so first reading publishes if already filled at boot
  for (int i = 0; i < 3; i++) {
    pots[i].lastRawFilled = !(digitalRead(pots[i].pin) == HIGH);
    pots[i].lastChangeMs = millis();
  }

  // Lights: power-up wiring check (2 passes of red/green/blue/white), then dark
  FastLED.addLeds<WS2811, LED_DATA_PIN, LED_ORDER>(leds, LED_COUNT);
  FastLED.setBrightness(LED_BRIGHTNESS);
  for (int step = 0; step < 8; step++) {
    paintTestStep(step);
    delay(LIGHTS_TEST_STEP_MS);
  }
  fill_solid(leds, LED_COUNT, CRGB::Black);
  FastLED.show();

  setup_wifi();

  // Mandatory OTA (fleet protocol): hostname = device, password = Wi-Fi
  ArduinoOTA.setHostname(PROP_NAME);
  ArduinoOTA.setPassword(WIFI_PASSWORD);
  ArduinoOTA.onStart([]() { mqttLogf("OTA update starting - back in ~30 s"); });
  ArduinoOTA.begin();

  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(512);
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.reconnect();
    delay(500);
    return;
  }
  ArduinoOTA.handle();
  if (!mqttClient.connected()) mqtt_reconnect();
  mqttClient.loop();

  readPots();
  updateLights();
  send_heartbeat();
  delay(10);
}
