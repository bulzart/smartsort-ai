#include <Arduino.h>
#include "esp_camera.h"
#include <WiFi.h>
#include <HTTPClient.h>

// ===================== 1. NETWORK CONFIG ==========================
const char* WIFI_SSID   = "";
const char* WIFI_PASS   = "";
const char* LAPTOP_IP   = "192.168.137.1";   // Windows Mobile Hotspot gateway IP
const int   SERVER_PORT = 5000;

// ===================== 2. HARDWARE PINS ===========================
const int PIN_LDR       = 1;   // GL5528 LDR voltage divider (ADC1 - Wi-Fi safe)
const int PIN_BUTTON    = 2;   // Pushbutton to GND (INPUT_PULLUP)
const int PIN_LED_GREEN = 38;  // Swap 38/39 if LEDs are reversed
const int PIN_LED_RED   = 39;
const int PIN_BUZZER    = 40;  // Passive buzzer (software tone - 0 timers used)
const int PIN_SERVO     = 41;  // SG90 Servo     (LEDC Channel 2 / Timer 1)
const int PIN_LED_PWM   = 42;  // IRFZ44N MOSFET (LEDC Channel 0 / Timer 0)

// ===================== 3. SERVO & PI PARAMETERS ===================
const int  ANGLE_FLAT       = 90;
const int  ANGLE_RECYCLABLE = 175;  // 85° tilt (step back to 170/165 if servo buzzes)
const int  ANGLE_NON_REC    = 5;    // 85° tilt (step back to 10/15 if servo buzzes)
const bool FAILSAFE_TILT_ON_NOT_SURE = false; // Flip to true once directions match

int                 TARGET_LIGHT    = 620;   // Auto-calibrated on boot
const float         KP              = 0.15f;
const float         KI              = 0.45f;
const int           MAX_LED_PWM     = 160;   // Proven safe limit from working sketch
const unsigned long LIGHT_SETTLE_MS = 1000;

float integralTerm = 0.0f;
int   currentPwm   = 0;

// ===================== OV3660 ESP32-S3 CAM PINOUT =================
#define PWDN_GPIO_NUM   -1
#define RESET_GPIO_NUM  -1
#define XCLK_GPIO_NUM   15
#define SIOD_GPIO_NUM    4
#define SIOC_GPIO_NUM    5
#define Y9_GPIO_NUM     16
#define Y8_GPIO_NUM     17
#define Y7_GPIO_NUM     18
#define Y6_GPIO_NUM     12
#define Y5_GPIO_NUM     10
#define Y4_GPIO_NUM      8
#define Y3_GPIO_NUM      9
#define Y2_GPIO_NUM     11
#define VSYNC_GPIO_NUM   6
#define HREF_GPIO_NUM    7
#define PCLK_GPIO_NUM   13

#if defined(ESP_ARDUINO_VERSION_MAJOR) && (ESP_ARDUINO_VERSION_MAJOR >= 3)
  #define LEDC_V3 1
#else
  #define LEDC_V3 0
#endif

// ===================== HARDWARE HELPERS ===========================
void setPanelBrightness(int duty) {
  duty = constrain(duty, 0, MAX_LED_PWM);
  currentPwm = duty;
#if LEDC_V3
  ledcWrite(PIN_LED_PWM, duty);
#else
  ledcWrite(0, duty);
#endif
}

void writeServoAngle(int angle) {
  angle = constrain(angle, 0, 180);
  int pulseUs = map(angle, 0, 180, 500, 2400);
  int duty    = (int)((pulseUs * 16384L) / 20000L); // 50 Hz, 14-bit resolution
#if LEDC_V3
  ledcWrite(PIN_SERVO, duty);
#else
  ledcWrite(2, duty);
#endif
}

void playBeep(int freqHz, int durationMs) {
  if (freqHz <= 0 || durationMs <= 0) return;
  long halfPeriodUs = 500000L / freqHz;
  long cycles = ((long)durationMs * 1000L) / (halfPeriodUs * 2L);
  for (long i = 0; i < cycles; i++) {
    digitalWrite(PIN_BUZZER, HIGH);
    delayMicroseconds(halfPeriodUs);
    digitalWrite(PIN_BUZZER, LOW);
    delayMicroseconds(halfPeriodUs);
  }
}

void setStatusLeds(bool green, bool red) {
  digitalWrite(PIN_LED_GREEN, green ? HIGH : LOW);
  digitalWrite(PIN_LED_RED,   red   ? HIGH : LOW);
}

int readLdrAveraged(int samples = 8) {
  long sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(PIN_LDR);
    delayMicroseconds(200);
  }
  return (int)(sum / samples);
}

void stabilizeLighting(unsigned long durationMs) {
  integralTerm = 0.0f;
  unsigned long startTime = millis();
  unsigned long prevPi    = startTime;

  while (millis() - startTime < durationMs) {
    unsigned long now = millis();
    if (now - prevPi >= 50) {
      float dt = (now - prevPi) / 1000.0f;
      prevPi = now;

      int   ldrVal = readLdrAveraged();
      float error  = (float)(TARGET_LIGHT - ldrVal);
      integralTerm = constrain(integralTerm + (KI * error * dt), 0.0f, (float)MAX_LED_PWM);
      setPanelBrightness((int)(KP * error + integralTerm));
    }
    delay(5);
  }
  Serial.printf("[PI] Settled LDR: %d / Target: %d | PWM: %d\n",
                readLdrAveraged(), TARGET_LIGHT, currentPwm);
}

// Includes quick flick to shake light wrappers free.
// For a plain smooth hold instead, replace lines 2-5 with: delay(900);
void tiltTray(int angle) {
  writeServoAngle(angle);
  delay(650);
  int backOff = (angle > ANGLE_FLAT) ? (angle - 15) : (angle + 15);
  writeServoAngle(backOff);
  delay(120);
  writeServoAngle(angle);
  delay(250);
  writeServoAngle(ANGLE_FLAT);
  delay(300);
}

// ===================== GEMINI BRIDGE CLIENT =======================
String classifyWithBridge(camera_fb_t* fb) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[WIFI] Reconnecting...");
    WiFi.reconnect();
    delay(1500);
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("[WIFI] Still disconnected -> not_sure");
      return "not_sure";
    }
  }

  HTTPClient http;
  String url = String("http://") + LAPTOP_IP + ":" + String(SERVER_PORT) + "/classify";
  Serial.printf("[HTTP] Calling: %s (ESP32 IP: %s)\n",
                url.c_str(), WiFi.localIP().toString().c_str());

  const char* headerKeys[] = {
    "X-Model", "X-Raw-Label", "X-Confidence", "X-Item", "X-Latency-Ms", "X-Reason"
  };

  http.begin(url);
  http.collectHeaders(headerKeys, 6); // Must be called BEFORE POST
  http.setTimeout(15000);
  http.addHeader("Content-Type", "image/jpeg");

  unsigned long t0 = millis();
  int httpCode = http.POST(fb->buf, fb->len);
  String verdict = "not_sure";

  if (httpCode == 200) {
    verdict = http.getString();
    verdict.trim();
    Serial.printf("[HTTP] 200 OK in %lums (%u bytes) -> verdict='%s'\n",
                  millis() - t0, (unsigned int)fb->len, verdict.c_str());
    Serial.printf("[GEMINI] model=%s | raw=%s | conf=%s | api=%sms | reason=%s\n",
                  http.header("X-Model").c_str(),
                  http.header("X-Raw-Label").c_str(),
                  http.header("X-Confidence").c_str(),
                  http.header("X-Latency-Ms").c_str(),
                  http.header("X-Reason").c_str());
    Serial.printf("[GEMINI] item='%s'\n", http.header("X-Item").c_str());
  } else {
    Serial.printf("[HTTP] Error code: %d (%s) | reason='%s'\n",
                  httpCode,
                  http.errorToString(httpCode).c_str(),
                  http.header("X-Reason").c_str());
  }

  http.end();
  return verdict;
}

void executeVerdict(const String& verdict) {
  Serial.printf("[ACTUATE] verdict='%s' | rec=%d | non_rec=%d | flat=%d\n",
                verdict.c_str(), ANGLE_RECYCLABLE, ANGLE_NON_REC, ANGLE_FLAT);
  if (verdict == "recyclable") {
    setStatusLeds(true, false);
    playBeep(1800, 120);
    tiltTray(ANGLE_RECYCLABLE);
  } else if (verdict == "non_recyclable") {
    setStatusLeds(false, true);
    playBeep(700, 180);
    tiltTray(ANGLE_NON_REC);
  } else if (verdict == "empty") {
    setStatusLeds(true, true);
    playBeep(1100, 70);
    delay(250);
  } else {
    setStatusLeds(true, true);
    playBeep(600, 100);
    delay(70);
    playBeep(600, 100);
    if (FAILSAFE_TILT_ON_NOT_SURE) {
      tiltTray(ANGLE_NON_REC);
    } else {
      Serial.println("[ACTUATE] Staying flat (not_sure debug mode)");
    }
  }
  setStatusLeds(false, false);
}

// ===================== SETUP & LOOP ===============================
void setup() {
  Serial.begin(115200);
  delay(800);
  Serial.println("\n=== SmartSort Gemini Bin (ESP32-S3) ===");

  pinMode(PIN_LDR,       INPUT);
  pinMode(PIN_BUTTON,    INPUT_PULLUP);
  pinMode(PIN_LED_GREEN, OUTPUT);
  pinMode(PIN_LED_RED,   OUTPUT);
  pinMode(PIN_BUZZER,    OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  setStatusLeds(false, false);

  // 1. Timer 0 (Channel 0) -> MOSFET LED Panel PWM
  Serial.println("[BOOT 1/5] Init MOSFET PWM...");
#if LEDC_V3
  ledcAttachChannel(PIN_LED_PWM, 1000, 8, 0);
#else
  ledcSetup(0, 1000, 8);
  ledcAttachPin(PIN_LED_PWM, 0);
#endif
  setPanelBrightness(0);

  // 2. Timer 1 (Channel 2) -> SG90 Servo (50 Hz, 14-bit)
  Serial.println("[BOOT 2/5] Init Servo...");
#if LEDC_V3
  ledcAttachChannel(PIN_SERVO, 50, 14, 2);
#else
  ledcSetup(2, 50, 14);
  ledcAttachPin(PIN_SERVO, 2);
#endif
  writeServoAngle(ANGLE_FLAT);

  // 3. Closed-hood LDR auto-calibration (55% target avoids clipping whites)
  Serial.println("[BOOT 3/5] Calibrating LDR...");
  int darkLdr = readLdrAveraged(16);
  setPanelBrightness(MAX_LED_PWM);
  delay(350);
  int brightLdr = readLdrAveraged(16);
  setPanelBrightness(0);

  int suggested = darkLdr + (int)((brightLdr - darkLdr) * 0.55f);
  Serial.printf("[CAL] Dark: %d | Bright (PWM %d): %d | Suggested Target: %d\n",
                darkLdr, MAX_LED_PWM, brightLdr, suggested);
  if (brightLdr > darkLdr + 100) {
    TARGET_LIGHT = suggested;
    Serial.printf("[CAL] Auto-set TARGET_LIGHT = %d\n", TARGET_LIGHT);
  }

  // 4. Timer 2 (Channel 4) -> OV3660 Camera
  Serial.println("[BOOT 4/5] Init Camera...");
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_4;
  config.ledc_timer   = LEDC_TIMER_2;
  config.pin_d0       = Y2_GPIO_NUM;
  config.pin_d1       = Y3_GPIO_NUM;
  config.pin_d2       = Y4_GPIO_NUM;
  config.pin_d3       = Y5_GPIO_NUM;
  config.pin_d4       = Y6_GPIO_NUM;
  config.pin_d5       = Y7_GPIO_NUM;
  config.pin_d6       = Y8_GPIO_NUM;
  config.pin_d7       = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;
  config.xclk_freq_hz = 10000000;
  config.frame_size   = psramFound() ? FRAMESIZE_VGA : FRAMESIZE_QVGA;
  config.pixel_format = PIXFORMAT_JPEG;
  config.jpeg_quality = 14;
  config.fb_count     = 1;
  config.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_location  = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;

  if (esp_camera_init(&config) != ESP_OK) {
    Serial.println("[ERR] Camera init failed!");
    return;
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s && s->id.PID == OV3660_PID) {
    s->set_vflip(s, 1);
    s->set_brightness(s, 0);
    s->set_contrast(s, 1);
    s->set_saturation(s, 0);
  }
  Serial.printf("[CAM] Ready (%s)\n", psramFound() ? "VGA 640x480 PSRAM" : "QVGA 320x240 DRAM");

  // 5. Connect to Laptop Mobile Hotspot
  Serial.printf("[BOOT 5/5] Connecting to Wi-Fi (%s)", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  WiFi.setSleep(false);
  while (WiFi.status() != WL_CONNECTED) {
    delay(400);
    Serial.print(".");
  }

  Serial.printf("\n[READY] ESP32 IP: %s (RSSI: %d dBm)\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
  setStatusLeds(true, false);
  playBeep(1500, 100);
  delay(80);
  playBeep(2000, 100);
  setStatusLeds(false, false);
}

void loop() {
  if (digitalRead(PIN_BUTTON) == LOW) {
    delay(40); // Debounce
    if (digitalRead(PIN_BUTTON) != LOW) return;

    Serial.println("\n--- Button Pressed: Starting Sort Cycle ---");
    playBeep(1200, 50);

    // 1. Stabilize chamber lighting
    stabilizeLighting(LIGHT_SETTLE_MS);

    // 2. Flush 3 stale frames so exposure settles on lit chamber
    for (int i = 0; i < 3; i++) {
      camera_fb_t* stale = esp_camera_fb_get();
      if (stale) esp_camera_fb_return(stale);
      delay(80);
    }

    // 3. Capture JPEG and shut off LEDs before Wi-Fi POST + Servo
    camera_fb_t* fb = esp_camera_fb_get();
    setPanelBrightness(0);

    if (!fb || fb->len < 4 || fb->buf[0] != 0xFF || fb->buf[1] != 0xD8) {
      Serial.println("[ERR] Camera capture failed");
      if (fb) esp_camera_fb_return(fb);
      executeVerdict("not_sure");
    } else {
      String verdict = classifyWithBridge(fb);
      esp_camera_fb_return(fb);
      executeVerdict(verdict);
    }

    while (digitalRead(PIN_BUTTON) == LOW) {
      delay(20);
    }
    delay(200);
    Serial.println("[READY]");
  }
  delay(10);
}