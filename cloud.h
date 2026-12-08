// cloud.h - sends readings to the Sailor Pets dashboard and applies its reply.
// Everything runs in a background task, so the screen never waits for WiFi.
// Include it once, in main.cpp only.
#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

// ---- change these ----
#define WIFI_SSID     "YOUR_WIFI_SSID"
#define WIFI_PASS     "YOUR_WIFI_PASSWORD"
#define CLOUD_URL     "https://sailor-pets-monitor.netlify.app/api/record"
#define SENSOR_KEY    "YOUR_SENSOR_KEY"
#define ROOM_ID       1                  // room ID shown on the Rooms page
#define POST_EVERY_MS 30000

// ---- set by the dashboard reply, read these in main.cpp ----
static volatile bool cloudPirEnabled = true;   // false = ignore the PIR sensor
static volatile bool cloudMuted      = false;  // true  = keep the buzzer silent
static volatile bool cloudOnline     = false;  // true  = the last post worked

// ---- latest reading, written by cloudSet() ----
static struct { float temp, hum; int gasRaw, gasRise; char gas[12]; bool motion, ready; } cloudLatest;
static portMUX_TYPE cloudLock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool cloudUrgent = false;      // post now instead of waiting

// Call this every time you read the sensors. It only stores the values.
static void cloudSet(float temp, float hum, int gasRaw, int gasRise, const char* gasStatus, bool motion) {
  portENTER_CRITICAL(&cloudLock);
  if (strcmp(gasStatus, "DANGER") == 0 && strcmp(cloudLatest.gas, "DANGER") != 0) cloudUrgent = true;
  cloudLatest.temp = temp;
  cloudLatest.hum = hum;
  cloudLatest.gasRaw = gasRaw;
  cloudLatest.gasRise = gasRise;
  strncpy(cloudLatest.gas, gasStatus, sizeof(cloudLatest.gas) - 1);
  cloudLatest.gas[sizeof(cloudLatest.gas) - 1] = 0;
  cloudLatest.motion = cloudLatest.motion || motion;   // keep motion until it has been sent
  cloudLatest.ready = true;
  portEXIT_CRITICAL(&cloudLock);
}

// Reads "name":1 or "name":0 from the reply. Leaves the flag alone if it is missing.
static void cloudReadFlag(const String& reply, const char* name, volatile bool& flag) {
  if (reply.indexOf(String("\"") + name + "\":1") >= 0) flag = true;
  else if (reply.indexOf(String("\"") + name + "\":0") >= 0) flag = false;
}

static void cloudPost() {
  float t, h; int raw, rise; char gas[12]; bool motion;
  portENTER_CRITICAL(&cloudLock);
  t = cloudLatest.temp; h = cloudLatest.hum; raw = cloudLatest.gasRaw; rise = cloudLatest.gasRise;
  strcpy(gas, cloudLatest.gas);
  motion = cloudLatest.motion;
  cloudLatest.motion = false;
  portEXIT_CRITICAL(&cloudLock);

  // a failed DHT read is sent as null
  char ts[12] = "null", hs[12] = "null";
  if (!isnan(t)) snprintf(ts, sizeof(ts), "%.1f", t);
  if (!isnan(h)) snprintf(hs, sizeof(hs), "%.1f", h);
  char body[256];
  snprintf(body, sizeof(body),
           "{\"key\":\"%s\",\"room_id\":%d,\"temperature\":%s,\"humidity\":%s,"
           "\"gas_raw\":%d,\"gas_rise\":%d,\"gas_status\":\"%s\",\"motion\":%d}",
           SENSOR_KEY, ROOM_ID, ts, hs, raw, rise, gas, motion ? 1 : 0);

  WiFiClientSecure client;
  client.setInsecure();                          // skips the certificate check
  HTTPClient http;
  http.setTimeout(8000);
  int code = -1;
  if (http.begin(client, CLOUD_URL)) {
    http.addHeader("Content-Type", "application/json");
    code = http.POST(body);
    if (code == 200) {
      String reply = http.getString();
      cloudReadFlag(reply, "pir", cloudPirEnabled);
      cloudReadFlag(reply, "mute", cloudMuted);
    }
    http.end();
  }
  cloudOnline = (code == 200);
  if (code != 200) {
    Serial.printf("cloud: post failed (%d)\n", code);
    portENTER_CRITICAL(&cloudLock);
    cloudLatest.motion = cloudLatest.motion || motion;   // try again next time
    portEXIT_CRITICAL(&cloudLock);
  }
}

static void cloudTask(void*) {
  uint32_t last = millis() - POST_EVERY_MS;      // first post as soon as a reading exists
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      cloudOnline = false;
    } else if (cloudLatest.ready && (millis() - last >= POST_EVERY_MS || cloudUrgent)) {
      cloudUrgent = false;
      last = millis();
      cloudPost();
    }
    vTaskDelay(500 / portTICK_PERIOD_MS);
  }
}

// Call once in setup()
static void cloudBegin() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  xTaskCreatePinnedToCore(cloudTask, "cloud", 10240, NULL, 1, NULL, 0);
}
