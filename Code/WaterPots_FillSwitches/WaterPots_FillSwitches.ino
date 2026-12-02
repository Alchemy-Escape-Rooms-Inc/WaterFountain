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
 * string, data straight from the S3 on GPIO12. One bulb per pot:
 * bulb #10 = Pot1, #20 = Pot2, #30 = Pot3 (counted from the first bulb).
 * Bulb ON while its pot is filled, OFF while empty. Everything else dark.
 *   LIGHTS_TEST -> whole string flashes red/green/blue/white for 30 s
 *   LIGHTS_AUTO -> stop the test early, back to pot bulbs
 *   LIGHTS_ON   -> (v1.8.0, owner 2026-12-02) every bulb steady white until
 *                  LIGHTS_AUTO or a reboot
 * The same flash runs once at power-up (before Wi-Fi) as a wiring check.
 * No new MQTT topics - both commands ride the existing /command topic.
 * v1.7.0 (2026-11-27, after the 11-26 game where the board went silent 5 s
 * after the fountain was switched on and stayed silent for 25 minutes):
 *   - Wi-Fi recovery no longer calls WiFi.reconnect() twice a second (that
 *     restarts the join before it can finish, so one dropped link could keep
 *     the board off the network until a power cycle). Now: one attempt every
 *     10 s, a full Wi-Fi restart after 60 s, and a reboot as the last resort
 *     after 3 minutes with no broker. The pots are read fresh at boot, so a
 *     reboot loses nothing.
 *   - Loop watchdog (30 s): a frozen loop reboots the board.
 *   - A RESET that arrives within 8 s of connecting is ignored (it is a
 *     retained replay and would reboot-loop the board).
 *   - A pot that already reads "filled" at boot / PUZZLE_RESET is called out
 *     on /log and in STATUS (AtReset=...): empty the pot, or its float switch
 *     or wire is open. An unplugged switch reads the same as "filled".
 *   - STATUS and the boot line carry why the board last restarted.
 *   - The power-up colour flash is skipped on a self-reboot.
 * ============================================
 */

#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <stdarg.h>
#include <ArduinoOTA.h>
#include <FastLED.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
// Forward decl so Arduino auto-prototypes compile
struct Pot;

#define VERSION    "1.8.0"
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
const unsigned long WIFI_RETRY_MS           = 10000;    // one join attempt per 10 s
const unsigned long WIFI_HARD_RESTART_MS    = 60000;    // then restart the Wi-Fi driver
const unsigned long NO_BROKER_REBOOT_MS     = 180000;   // last resort: reboot after 3 min offline
const unsigned long COMMAND_GRACE_MS        = 8000;     // ignore RESET right after connect (retained replay)
const int           LOOP_WDT_S              = 30;

// ── Lights (WS2811 IP68 bulb string) ───────────────────────────────────────
#define LED_DATA_PIN   12            // LED signal line (owner 11-26)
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
bool lightsAllOn = false;             // LIGHTS_ON: every bulb steady white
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
unsigned long lastBrokerOkMs = 0;     // last time the broker link was up
unsigned long mqttConnectedAtMs = 0;  // start of the retained-replay grace window
unsigned long wifiLostSinceMs = 0;    // 0 = Wi-Fi is up
unsigned long lastWifiAttemptMs = 0;
bool wifiHardRestarted = false;
unsigned int mqttReconnects = 0;
char potsAtReset[4] = "???";          // E/F per pot as read at boot or PUZZLE_RESET

const char* resetReasonText() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power-on";
    case ESP_RST_SW:       return "self-reboot";
    case ESP_RST_PANIC:    return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "watchdog";
    case ESP_RST_BROWNOUT: return "BROWNOUT(power sag)";
    case ESP_RST_EXT:      return "reset-pin";
    default:               return "other";
  }
}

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

void showAllOn() {
  fill_solid(leds, LED_COUNT, CRGB::White);
  FastLED.show();
  lastLightsRefresh = millis();
}

void startLightsTest() {
  lightsAllOn = false;
  lightsTesting = true;
  lightsTestStart = millis();
  lightsTestStep = -1;
}

void stopLightsTest() {
  lightsTesting = false;
  lightsAllOn = false;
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
  if (now - lastLightsRefresh >= LIGHTS_REFRESH_MS) {
    if (lightsAllOn) showAllOn(); else showPotLights();
  }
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
  notePotsAtReset("PUZZLE_RESET");
}

// Remember (and warn about) pots that already read "filled" at the start.
// HIGH = filled, and an unplugged / broken switch wire is also HIGH, so a pot
// that is "filled" before anyone has poured water needs a human look.
void notePotsAtReset(const char* when) {
  bool any = false;
  for (int i = 0; i < 3; i++) {
    potsAtReset[i] = pots[i].filled ? 'F' : 'E';
    if (pots[i].filled) any = true;
  }
  potsAtReset[3] = '\0';
  if (any) {
    mqttLogf("[WARN] at %s pots read %s (E=empty F=filled): a pot that is F now is either not emptied, or its float switch / wire is open",
             when, potsAtReset);
  } else {
    mqttLogf("[OK] at %s all three pots read empty", when);
  }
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
    char buf[288];
    const char* state = allPotsFilledLast ? "ALL_FILLED" : "WAITING";
    snprintf(buf, sizeof(buf),
             "STATUS:%s:UP%lus:RSSI%d:v%s:IP:%s:OTA:3232:Pot1=%s:Pot2=%s:Pot3=%s:AtReset=%s:Raw=%d%d%d:Boot=%s:Reconnects=%u",
             state, millis() / 1000, WiFi.RSSI(), VERSION, WiFi.localIP().toString().c_str(),
             pots[0].filled ? "filled" : "empty",
             pots[1].filled ? "filled" : "empty",
             pots[2].filled ? "filled" : "empty",
             potsAtReset,
             digitalRead(PIN_POT1), digitalRead(PIN_POT2), digitalRead(PIN_POT3),
             resetReasonText(), mqttReconnects);
    mqttClient.publish(MQTT_TOPIC_COMMAND, buf);
    Serial.printf("[MQTT] STATUS -> %s\n", buf);
    return;
  }

  // RESET → reboot
  if (strcmp(msg, "RESET") == 0 || strcmp(msg, "REBOOT") == 0 || strcmp(msg, "RESTART") == 0) {
    if (millis() - mqttConnectedAtMs < COMMAND_GRACE_MS) {
      mqttLogf("RESET ignored (retained replay within %lu s of connect)", COMMAND_GRACE_MS / 1000);
      return;
    }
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

  // LIGHTS_ON: every bulb steady white until LIGHTS_AUTO or a reboot
  if (strcmp(msg, "LIGHTS_ON") == 0) {
    lightsTesting = false;
    lightsAllOn = true;
    showAllOn();
    mqttClient.publish(MQTT_TOPIC_COMMAND, "OK");
    mqttLogf("[LIGHTS] all %d bulbs ON (white) until LIGHTS_AUTO", LED_COUNT);
    return;
  }

  // LIGHTS_AUTO: stop the test, back to pot bulbs
  if (strcmp(msg, "LIGHTS_AUTO") == 0) {
    stopLightsTest();
    mqttClient.publish(MQTT_TOPIC_COMMAND, "OK");
    mqttLogf("[LIGHTS] back to pot bulbs");
    return;
  }

  // Our own replies (and WatchTower's empty retained-erase) are not commands.
  if (msg[0] == '\0' || strcmp(msg, "PONG") == 0 || strcmp(msg, "OK") == 0 ||
      strncmp(msg, "STATUS:", 7) == 0) return;
  Serial.printf("[MQTT] Unknown command: %s\n", msg);
}

// ── WiFi ───────────────────────────────────────────────────────────────────
void setup_wifi() {
  Serial.printf("[WIFI] Connecting to %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);          // no modem sleep: steadier link next to the pump
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  // Wait up to 20 s, then carry on: loop() keeps retrying (and reboots as a
  // last resort), and the pots/lights work meanwhile. It used to wait forever.
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(500);
    esp_task_wdt_reset();
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WIFI] Connected, IP=%s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\n[WIFI] not connected yet - will keep trying in the background");
  }
}

// Called every loop. Returns true when Wi-Fi is up.
bool serviceWiFi() {
  unsigned long now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    if (wifiLostSinceMs != 0) {
      Serial.printf("[WIFI] back after %lus\n", (now - wifiLostSinceMs) / 1000);
      wifiLostSinceMs = 0;
      wifiHardRestarted = false;
    }
    return true;
  }
  if (wifiLostSinceMs == 0) {
    wifiLostSinceMs = now ? now : 1;
    lastWifiAttemptMs = now;      // give the driver's own auto-reconnect 10 s first
    Serial.println("[WIFI] link lost");
    return false;
  }
  if (!wifiHardRestarted && now - wifiLostSinceMs >= WIFI_HARD_RESTART_MS) {
    wifiHardRestarted = true;
    lastWifiAttemptMs = now;
    Serial.println("[WIFI] still down after 60 s - restarting the Wi-Fi driver");
    WiFi.disconnect(true);
    delay(200);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    return false;
  }
  if (now - lastWifiAttemptMs >= WIFI_RETRY_MS) {
    lastWifiAttemptMs = now;
    Serial.println("[WIFI] retrying join");
    WiFi.reconnect();
  }
  return false;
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
    mqttConnectedAtMs = millis();
    lastBrokerOkMs = millis();
    mqttReconnects++;
    mqttClient.subscribe(MQTT_TOPIC_COMMAND);
    mqttClient.publish(MQTT_TOPIC_STATUS, "ONLINE");
    mqttLogf("%s v%s online at IP %s (OTA :3232) | last restart: %s | connect #%u | up %lus | pots at start %s",
             PROP_NAME, VERSION, WiFi.localIP().toString().c_str(),
             resetReasonText(), mqttReconnects, millis() / 1000, potsAtReset);
    // Republish current pot state on reconnect
    for (int i = 0; i < 3; i++) {
      char payload[32];
      formatPotPayload(pots[i], payload, sizeof(payload));
      mqttClient.publish(pots[i].topic, payload, true);
    }
    mqttClient.publish(MQTT_TOPIC_POTS_FILLED, allPotsFilledLast ? "true" : "false", true);
    if (mqttReconnects == 1 && strchr(potsAtReset, 'F') != nullptr) {
      mqttLogf("[WARN] at boot pots read %s (E=empty F=filled): a pot that is F is either not emptied, or its float switch / wire is open",
               potsAtReset);
    }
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

  // (v1.7.0: the pots are read once, honestly, at the end of setup(); the real
  // state is published when the broker connects.)

  // Loop watchdog: a frozen loop reboots the board instead of leaving it deaf.
  esp_task_wdt_config_t wdtCfg = { .timeout_ms = LOOP_WDT_S * 1000U, .idle_core_mask = 0, .trigger_panic = true };
  esp_task_wdt_reconfigure(&wdtCfg);
  esp_task_wdt_add(NULL);

  // Lights: power-up wiring check (2 passes of red/green/blue/white), then dark.
  // Skipped when the board restarted itself (no light show mid-game).
  FastLED.addLeds<WS2811, LED_DATA_PIN, LED_ORDER>(leds, LED_COUNT);
  FastLED.setBrightness(LED_BRIGHTNESS);
  if (esp_reset_reason() == ESP_RST_POWERON || esp_reset_reason() == ESP_RST_EXT) {
    for (int step = 0; step < 8; step++) {
      paintTestStep(step);
      delay(LIGHTS_TEST_STEP_MS);
    }
  }
  fill_solid(leds, LED_COUNT, CRGB::Black);
  FastLED.show();

  setup_wifi();

  // Mandatory OTA (fleet protocol): hostname = device, password = Wi-Fi
  ArduinoOTA.setHostname(PROP_NAME);
  ArduinoOTA.setPassword(WIFI_PASSWORD);
  ArduinoOTA.onStart([]() { mqttLogf("OTA update starting - back in ~30 s"); });
  ArduinoOTA.onProgress([](unsigned int, unsigned int) { esp_task_wdt_reset(); });
  ArduinoOTA.begin();

  mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(512);
  mqttClient.setSocketTimeout(5);   // a dead broker must not hold the loop long

  // First honest reading of the three switches (settle 100 ms), remembered for STATUS.
  delay(100);
  for (int i = 0; i < 3; i++) {
    bool rawFilled = (digitalRead(pots[i].pin) == HIGH);
    pots[i].filled = rawFilled;
    pots[i].lastRawFilled = rawFilled;
    pots[i].lastChangeMs = millis();
  }
  allPotsFilledLast = pots[0].filled && pots[1].filled && pots[2].filled;
  for (int i = 0; i < 3; i++) potsAtReset[i] = pots[i].filled ? 'F' : 'E';
  potsAtReset[3] = '\0';
  showPotLights();
  lastBrokerOkMs = millis();
}

void loop() {
  esp_task_wdt_reset();

  // The pots and their bulbs always run, with or without the network.
  readPots();
  updateLights();

  bool wifiUp = serviceWiFi();
  if (wifiUp) {
    ArduinoOTA.handle();
    if (!mqttClient.connected()) mqtt_reconnect();
    mqttClient.loop();
    if (mqttClient.connected()) lastBrokerOkMs = millis();
    send_heartbeat();
  }

  // Last resort: no broker for 3 minutes -> reboot. Nothing is lost (the pots
  // are read fresh at boot) and it cures any stuck network state.
  if (millis() - lastBrokerOkMs > NO_BROKER_REBOOT_MS) {
    Serial.println("[NET] no broker for 3 minutes - rebooting");
    delay(100);
    ESP.restart();
  }
  delay(10);
}
