const int ALERT_LOW_PCT  = 20;
const int ALERT_HIGH_PCT = 97;
const int ALERT_HYST     = 5;

const float TANK_EMPTY_CM = 32.0;
const float TANK_FULL_CM  = 21.0;

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <esp_task_wdt.h>

#include "secrets.h"

const char* WIFI_SSID   = SECRET_WIFI_SSID;
const char* WIFI_PASS   = SECRET_WIFI_PASS;
const char* TS_API_KEY  = SECRET_TS_API_KEY;

const char* WA_URL_FULL  =
  "https://api.whatabot.net/whatsapp/sendMessage?text=RXT.+TNK-1+-+Tinaco+lleno"
  "&apikey=" SECRET_WA_APIKEY "&phone=" SECRET_WA_PHONE;
const char* WA_URL_EMPTY =
  "https://api.whatabot.net/whatsapp/sendMessage?text=RXT.+TNK-1+-+Tinaco+casi+vacio"
  "&apikey=" SECRET_WA_APIKEY "&phone=" SECRET_WA_PHONE;
const uint32_t ALERT_CHECK_MS = 2000;

const uint32_t POST_INTERVAL_MS = 20000;
const uint32_t WDT_TIMEOUT_MS   = 30000;
const uint16_t HTTP_TIMEOUT_MS  = 10000;

const int MIN_VALID_MM = 1;
const int MAX_VALID_MM = 6000;

const int BLIND_ZONE_MM  = 220;
const int BLIND_GUARD_MM = 400;
const uint8_t MISSED_REPLIES_BLIND = 3;

#define SENSOR_RX D7
#define SENSOR_TX D6
#define SENSOR_BAUD 9600
#define SENSOR_TRIGGER_BYTE 0x01
const uint32_t TRIGGER_INTERVAL_MS = 500;

#if defined(LED_BUILTIN)
  #define STATUS_LED LED_BUILTIN
  #define LED_ON  LOW
  #define LED_OFF HIGH
#else
  #define STATUS_LED D10
  #define LED_ON  HIGH
  #define LED_OFF LOW
#endif

void blink(uint8_t times, uint16_t ms) {
  for (uint8_t i = 0; i < times; i++) {
    digitalWrite(STATUS_LED, LED_ON);
    delay(ms);
    digitalWrite(STATUS_LED, LED_OFF);
    if (i + 1 < times) delay(ms);
  }
}

const uint8_t N_SAMPLES = 7;
int samples[N_SAMPLES];
uint8_t sampleIdx = 0, sampleCount = 0;
uint32_t lastValidMs = 0;
int lastRealMM = 100000;
uint8_t missedReplies = 0;

void pushSample(int mm) {
  samples[sampleIdx] = mm;
  sampleIdx = (sampleIdx + 1) % N_SAMPLES;
  if (sampleCount < N_SAMPLES) sampleCount++;
  lastValidMs = millis();
}

int medianMM() {
  if (sampleCount == 0) return -1;
  int tmp[N_SAMPLES];
  for (uint8_t i = 0; i < sampleCount; i++) tmp[i] = samples[i];
  for (uint8_t i = 1; i < sampleCount; i++) {          // insertion sort
    int v = tmp[i]; int j = i - 1;
    while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; j--; }
    tmp[j + 1] = v;
  }
  return tmp[sampleCount / 2];
}

void parseLine(const char* line) {
  String s(line);
  int eq = s.indexOf('=');
  int mm = s.indexOf("mm");
  if (eq < 0 || mm <= eq) return;
  int d = s.substring(eq + 1, mm).toInt();
  missedReplies = 0;
  if (d > MAX_VALID_MM) return;
  if (d >= MIN_VALID_MM && d > BLIND_ZONE_MM) {
    lastRealMM = d;
    pushSample(d);
    return;
  }

  if (d >= MIN_VALID_MM) lastRealMM = d;
  if (lastRealMM <= BLIND_GUARD_MM) pushSample(0);
}

void pollSensor() {
  static char buf[32];
  static uint8_t len = 0;

  static uint32_t lastTrigger = 0;
  if (millis() - lastTrigger >= TRIGGER_INTERVAL_MS) {
    lastTrigger = millis();
    if (missedReplies < 255) missedReplies++;
    if (missedReplies > MISSED_REPLIES_BLIND && lastRealMM <= BLIND_GUARD_MM) pushSample(0);
    Serial1.write(SENSOR_TRIGGER_BYTE);
  }

  while (Serial1.available()) {
    char c = Serial1.read();
    if (c == '\n' || c == '\r') {
      if (len) { buf[len] = '\0'; parseLine(buf); len = 0; }
    } else if (len < sizeof(buf) - 1) {
      buf[len++] = c;
    } else {
      len = 0;
    }
  }
}

void selectExternalAntenna() {
#if defined(CONFIG_IDF_TARGET_ESP32C6)
  pinMode(3, OUTPUT);  digitalWrite(3, LOW);
  delay(100);
  pinMode(14, OUTPUT); digitalWrite(14, HIGH);
#endif
}

bool ensureWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.println("[wifi] connecting...");
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
    delay(250);
    esp_task_wdt_reset();
    pollSensor();
  }
  bool ok = WiFi.status() == WL_CONNECTED;
  Serial.printf("[wifi] %s  RSSI=%d dBm\n", ok ? "up" : "FAILED", ok ? WiFi.RSSI() : 0);
  return ok;
}

int levelPercent(int mm) {
  float cm  = mm / 10.0f;
  float pct = 100.0f * (TANK_EMPTY_CM - cm) / (TANK_EMPTY_CM - TANK_FULL_CM);
  return (int)roundf(constrain(pct, 0.0f, 100.0f));
}

bool httpGet(const char* url) {
  WiFiClientSecure client;
  client.setInsecure()
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(client, url);
  int code = http.GET();
  http.end();
  Serial.printf("[wa] HTTP %d\n", code);
  return code >= 200 && code < 300;
}

bool fullArmed  = true;
bool emptyArmed = true;

void checkAlerts(int pct) {
  if (fullArmed && pct > ALERT_HIGH_PCT) {
    Serial.printf("[wa] level %d %% -> sending 'lleno'\n", pct);
    if (ensureWiFi() && httpGet(WA_URL_FULL)) { fullArmed = false; blink(2, 150); }
  } else if (!fullArmed && pct < ALERT_HIGH_PCT - ALERT_HYST) {
    fullArmed = true;
  }

  if (emptyArmed && pct < ALERT_LOW_PCT) {
    Serial.printf("[wa] level %d %% -> sending 'casi vacio'\n", pct);
    if (ensureWiFi() && httpGet(WA_URL_EMPTY)) { emptyArmed = false; blink(2, 150); }
  } else if (!emptyArmed && pct > ALERT_LOW_PCT + ALERT_HYST) {
    emptyArmed = true;
  }
}

void postReading(int mm) {
  int pct = levelPercent(mm);

  String url = "http://api.thingspeak.com/update?api_key=";
  url += TS_API_KEY;
  url += "&field1=" + String(pct);

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.begin(client, url);
  int code = http.GET();
  String body = (code > 0) ? http.getString() : "";
  http.end();

  Serial.printf("[ts] HTTP %d  entry=%s  level=%d %%  dist=%d mm\n",
                code, body.c_str(), pct, mm);

  bool sent = (code == 200) && body.toInt() > 0;
  if (sent) blink(1, 150);
  else      blink(3, 80);
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nREXTRONIX. tinaco monitor — XIAO");

  pinMode(STATUS_LED, OUTPUT);
  digitalWrite(STATUS_LED, LED_OFF);

  esp_task_wdt_config_t wdt = {
    .timeout_ms = WDT_TIMEOUT_MS,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  if (esp_task_wdt_reconfigure(&wdt) != ESP_OK) esp_task_wdt_init(&wdt);
  esp_task_wdt_add(NULL);

  Serial1.begin(SENSOR_BAUD, SERIAL_8N1, SENSOR_RX, SENSOR_TX);

  selectExternalAntenna();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  ensureWiFi();
}

void loop() {
  esp_task_wdt_reset();
  pollSensor();

  bool fresh = sampleCount > 0 && (millis() - lastValidMs) < 10000;

  static uint32_t lastAlertCheck = 0;
  if (fresh && millis() - lastAlertCheck >= ALERT_CHECK_MS) {
    lastAlertCheck = millis();
    checkAlerts(levelPercent(medianMM()));
  }

  static uint32_t lastPost = 0;
  if (millis() - lastPost >= POST_INTERVAL_MS) {
    lastPost = millis();

    int mm = medianMM();

    if (!fresh) {
      Serial.println("[sensor] no valid reading in 10 s, skipping post");
    } else if (ensureWiFi()) {
      postReading(mm);
    }
  }

  delay(10);
}
