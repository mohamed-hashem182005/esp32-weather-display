/* Weather Display | Wokwi ESP32 DevKitC V4
 * Open-Meteo current weather -> 128x64 SSD1306 OLED over I2C.
 * Press Play in Wokwi. No API key or physical board required.
 */
#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ArduinoJson.h>  // v7
#include <math.h>

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

// ============================== CONFIG ==============================
constexpr char WIFI_SSID[] = "Wokwi-GUEST";
constexpr char WIFI_PASSWORD[] = "";  // Wokwi's virtual network is open
constexpr int WIFI_CHANNEL = 6;
constexpr char DISPLAY_CITY[] = "Cairo";  // ASCII label, up to 21 characters
constexpr double LATITUDE = 30.0444;
constexpr double LONGITUDE = 31.2357;
constexpr uint8_t OLED_ADDRESS = 0x3C;
constexpr int SDA_PIN = 21;
constexpr int SCL_PIN = 22;
// ====================================================================

constexpr uint32_t REFRESH_MS = 10UL * 60 * 1000;
constexpr uint32_t NETWORK_RETRY_MS = 30UL * 1000;
constexpr uint32_t WIFI_WAIT_MS = 15UL * 1000;
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
bool oledReady = false;
uint32_t nextUpdate = 0;

// The default GFX font is 6 pixels wide at size 1, so 21 chars fit.
void printShort(const char *text) {
  for (uint8_t i = 0; i < 21 && text[i]; ++i) {
    const uint8_t c = static_cast<uint8_t>(text[i]);
    oled.write(c >= 32 && c <= 126 ? c : '?');
  }
}

void showMessage(const char *title, const char *line, const char *hint) {
  Serial.println(title);
  Serial.println(line);
  if (!oledReady) return;
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setCursor(0, 5);
  printShort(title);
  oled.drawFastHLine(0, 17, 128, SSD1306_WHITE);
  oled.setCursor(0, 27);
  printShort(line);
  oled.setCursor(0, 45);
  printShort(hint);
  oled.display();
}

void showWeather(float temp, const char *condition) {
  Serial.print(DISPLAY_CITY);
  Serial.print(F(": "));
  Serial.print(temp, 1);
  Serial.print(F(" C, "));
  Serial.println(condition);
  if (!oledReady) return;
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setCursor(0, 0);
  printShort(DISPLAY_CITY);
  oled.drawFastHLine(0, 12, 128, SSD1306_WHITE);
  oled.setTextSize(2);
  oled.setCursor(0, 22);
  oled.print(temp, 1);
  oled.print(F(" C"));
  oled.setTextSize(1);
  oled.setCursor(0, 50);
  printShort(condition);
  oled.display();
}

// Map Open-Meteo's WMO weather codes to short, OLED-friendly labels.
const char *weatherLabel(int code) {
  switch (code) {
    case 0: return "Clear sky";
    case 1: return "Mainly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing drizzle";
    case 61: case 63: case 65: return "Rain";
    case 66: case 67: return "Freezing rain";
    case 71: case 73: case 75: case 77: return "Snow";
    case 80: case 81: case 82: return "Rain showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunderstorm";
    case 96: case 99: return "Thunderstorm + hail";
    default: return "Unknown condition";
  }
}

bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  showMessage("Connecting Wi-Fi", "Waiting for network", "");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD, WIFI_CHANNEL);
  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < WIFI_WAIT_MS) {
    delay(200);
  }
  return WiFi.status() == WL_CONNECTED;
}

uint32_t fetchWeather() {
  WiFiClientSecure tls;
  // Classroom/demo only: HTTPS encrypts, but the server is NOT authenticated.
  // For real use, verify the server against a trusted CA; see the guide.
  tls.setInsecure();
  tls.setHandshakeTimeout(10);  // seconds on ESP32
  HTTPClient http;
  // HTTP/1.0 avoids a chunked body when parsing the stream directly.
  http.useHTTP10(true);
  http.setTimeout(8000);
  String url = F("https://api.open-meteo.com/v1/forecast?latitude=");
  url += String(LATITUDE, 4);
  url += F("&longitude=");
  url += String(LONGITUDE, 4);
  url += F("&current=temperature_2m,weather_code&temperature_unit=celsius");
  if (!http.begin(tls, url)) {
    showMessage("Weather unavailable", "HTTPS setup failed", "Check network");
    return NETWORK_RETRY_MS;
  }

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    if (code < 0) {
      Serial.print(F("Transport error: "));
      Serial.println(code);
      showMessage("Weather unavailable", "HTTPS request failed", "Check internet");
      return NETWORK_RETRY_MS;
    }
    char status[16];
    snprintf(status, sizeof(status), "HTTP %d", code);
    const char *hint = code == 400 ? "Check coordinates" :
                       code == 429 ? "Rate limit: wait" : "Retry in 10 min";
    showMessage("Weather API error", status, hint);
    return REFRESH_MS;
  }

  // Retain only the two values the OLED needs, not the full response body.
  JsonDocument filter;
  filter["current"]["temperature_2m"] = true;
  filter["current"]["weather_code"] = true;
  JsonDocument weather;
  const DeserializationError err = deserializeJson(
      weather, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (err) {
    Serial.println(err.c_str());
    showMessage("Weather unavailable", "Invalid API response", "Retry in 10 min");
    return REFRESH_MS;
  }
  const JsonVariantConst temp = weather["current"]["temperature_2m"];
  const JsonVariantConst codeValue = weather["current"]["weather_code"];
  if (!temp.is<float>() || !isfinite(temp.as<float>()) || !codeValue.is<int>()) {
    showMessage("Weather unavailable", "Missing weather data", "Retry in 10 min");
    return REFRESH_MS;
  }
  showWeather(temp.as<float>(), weatherLabel(codeValue.as<int>()));
  return REFRESH_MS;
}

void setup() {
  Serial.begin(115200);
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.beginTransmission(OLED_ADDRESS);
  // Don't call Wire.begin again inside the display library.
  oledReady = Wire.endTransmission() == 0 &&
      oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS, false, false);
  if (oledReady) {
    oled.setTextColor(SSD1306_WHITE);
    oled.setTextWrap(false);
  } else {
    Serial.println(F("OLED not found/init failed: check wires, 0x3C or 0x3D."));
  }
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  showMessage("Weather Display", "Starting...", "");
  nextUpdate = millis();
}

void loop() {
  static bool seenOnline = false;
  // Don't wait for the 10-minute timer if a previously working Wi-Fi drops.
  if (seenOnline && WiFi.status() != WL_CONNECTED) {
    seenOnline = false;
    showMessage("Wi-Fi lost", "Reconnecting soon", "");
    nextUpdate = millis();
  }
  // A signed delta keeps scheduling correct through millis() wraparound.
  if (static_cast<int32_t>(millis() - nextUpdate) >= 0) {
    uint32_t waitMs;
    seenOnline = connectWiFi();
    if (seenOnline) {
      waitMs = fetchWeather();
    } else {
      showMessage("Wi-Fi unavailable", "Check Wokwi network", "Retry in 30 sec");
      waitMs = NETWORK_RETRY_MS;
    }
    nextUpdate = millis() + waitMs;
  }
  delay(50);
}
