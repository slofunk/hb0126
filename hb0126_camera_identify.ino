// HackerBox 0126 "Imitation Game" -- ESP Edge Platform (ESP32-S3 N16R8 CAM)
// "Point it at something, press the button, Claude tells you what it is."
// Camera (OV5640 via FPC) -> JPEG -> base64 -> Anthropic vision -> text on OLED.
//
// Arduino IDE board settings (PSRAM is REQUIRED here):
//   Board: "ESP32S3 Dev Module" | PSRAM: "OPI PSRAM" | Flash: "16MB (128Mb)"
//   Partition: >=3MB app | USB CDC On Boot: Enabled
//
// Camera pin map = CAMERA_MODEL_ESP32S3_EYE, confirmed for this dual-USB-C
// N16R8 CAM dev board. If esp_camera_init() fails:
//   0x105 (NOT_FOUND)      -> wrong pins OR FPC not seated/latched OR weak USB power
//   0x106 (NOT_SUPPORTED)  -> sensor detected but not enabled; update ESP32 core to 3.x
// The sketch prints the detected sensor PID on boot (OV2640=0x26, OV5640=0x56).

#include "esp_camera.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "mbedtls/base64.h"

// ---------- Camera pins (ESP32S3_EYE map) -- the ONE block to swap if init fails ----------
#define PWDN_GPIO_NUM  -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM  15
#define SIOD_GPIO_NUM  4
#define SIOC_GPIO_NUM  5
#define Y9_GPIO_NUM    16
#define Y8_GPIO_NUM    17
#define Y7_GPIO_NUM    18
#define Y6_GPIO_NUM    12
#define Y5_GPIO_NUM    10
#define Y4_GPIO_NUM    8
#define Y3_GPIO_NUM    9
#define Y2_GPIO_NUM    11
#define VSYNC_GPIO_NUM 6
#define HREF_GPIO_NUM  7
#define PCLK_GPIO_NUM  13

// ---------- OLED (board pins: SDA=2, SCL=1) ----------
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define I2C_SDA 2
#define I2C_SCL 1
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

#define BUTTON_PIN 3   // active-HIGH, INPUT_PULLDOWN

// ---------- WiFi / key ----------
const char* ssid = "your wifi id";
const char* password = "your wifi password";
const String anthropic_api_key = "sk-ant-your-key-here";

bool setupCamera() {
  camera_config_t c;
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer   = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;  c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;  c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;  c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;  c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM;  c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM; c.pin_href = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM; c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM;  c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;          // OV5640 is happy at 20 MHz; try 24M if flaky
  c.frame_size = FRAMESIZE_VGA;        // 640x480 -- plenty for "what is this", small payload
  c.pixel_format = PIXFORMAT_JPEG;
  c.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  c.fb_location = CAMERA_FB_IN_PSRAM;
  c.jpeg_quality = 12;
  c.fb_count = 1;

  esp_err_t err = esp_camera_init(&c);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x\n", err);
    return false;
  }
  sensor_t *s = esp_camera_sensor_get();
  Serial.printf("Camera OK. Sensor PID = 0x%x\n", s->id.PID);  // 0x26=OV2640, 0x56=OV5640
  s->set_vflip(s, 1);                  // these modules image upside-down by default
  return true;
}

// Capture a frame and ask Claude what it is. Returns the answer text.
String captureAndIdentify() {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) return "Camera capture failed";
  Serial.printf("JPEG %u bytes\n", (unsigned)fb->len);

  // base64-encode the JPEG into a PSRAM buffer
  size_t b64cap = 4 * ((fb->len + 2) / 3) + 1;
  uint8_t *b64 = (uint8_t *)heap_caps_malloc(b64cap, MALLOC_CAP_SPIRAM);
  size_t b64len = 0;
  if (!b64 || mbedtls_base64_encode(b64, b64cap, &b64len, fb->buf, fb->len) != 0) {
    esp_camera_fb_return(fb);
    if (b64) free(b64);
    return "Encode failed";
  }
  esp_camera_fb_return(fb);            // JPEG copied into b64; release the frame

  // Build the request body in PSRAM (NOT a String -- 50KB+ would shred the heap)
  const char *pre =
    "{\"model\":\"claude-haiku-4-5\",\"max_tokens\":80,"
    "\"system\":\"Name the main object in the image in one short phrase. No preamble.\","
    "\"messages\":[{\"role\":\"user\",\"content\":["
    "{\"type\":\"image\",\"source\":{\"type\":\"base64\","
    "\"media_type\":\"image/jpeg\",\"data\":\"";
  const char *post =
    "\"}},{\"type\":\"text\",\"text\":\"What is this?\"}]}]}";
  size_t preLen = strlen(pre), postLen = strlen(post);
  size_t total = preLen + b64len + postLen;
  char *body = (char *)heap_caps_malloc(total + 1, MALLOC_CAP_SPIRAM);
  if (!body) { free(b64); return "OOM building request"; }
  memcpy(body, pre, preLen);
  memcpy(body + preLen, b64, b64len);
  memcpy(body + preLen + b64len, post, postLen);
  free(b64);

  HTTPClient http;
  http.begin("https://api.anthropic.com/v1/messages");
  http.addHeader("x-api-key", anthropic_api_key);
  http.addHeader("anthropic-version", "2023-06-01");
  http.addHeader("Content-Type", "application/json");

  int code = http.POST((uint8_t *)body, total);
  String reply = "";
  if (code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString()))
      reply = doc["content"][0]["text"].as<String>();
  } else {
    Serial.println("Claude error " + String(code) + ": " + http.getString());
    reply = "(API error " + String(code) + ")";
  }
  http.end();
  free(body);
  return reply;
}

void setup() {
  Serial.begin(115200);
  delay(1000);
  pinMode(BUTTON_PIN, INPUT_PULLDOWN);

  Wire.begin(I2C_SDA, I2C_SCL);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) { Serial.println("OLED fail"); while (1); }

  if (!psramFound()) { displayMessage("Enable PSRAM!"); while (1); }

  displayMessage("Starting camera...");
  if (!setupCamera()) { displayMessage("Camera init FAIL\nsee serial"); while (1); }

  displayMessage("Connecting WiFi...");
  WiFi.begin(ssid, password);
  WiFi.setSleep(false);
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }

  displayMessage("Point & press");
}

void loop() {
  if (digitalRead(BUTTON_PIN) != HIGH) return;
  delay(50);
  while (digitalRead(BUTTON_PIN) == HIGH) ;   // wait for release
  delay(100);

  displayMessage("Looking...");
  String what = captureAndIdentify();
  Serial.println("Claude: " + what);
  displayMultilineText(what);
  delay(4000);                                 // hold the answer on screen
  displayMessage("Point & press");
}

void displayMessage(String msg) {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println(msg);
  display.display();
}

void displayMultilineText(String text) {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  int maxCharsPerLine = 21, lineHeight = 10, y = 0;
  while (text.length() > 0 && y < SCREEN_HEIGHT) {
    String line = text.substring(0, maxCharsPerLine);
    text = text.substring(min((unsigned int)maxCharsPerLine, text.length()));
    display.setCursor(0, y);
    display.println(line);
    y += lineHeight;
  }
  display.display();
}
