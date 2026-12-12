/* Weather Display | Wokwi ESP32 DevKitC V4
 * Open-Meteo current weather -> 128x64 SSD1306 OLED over I2C.
 * Five screens rotate on the display. Press Play in Wokwi.
 * No API key or physical board required.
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
constexpr char DISPLAY_CITY[] = "Cairo";  // ASCII label, up to 15 characters
constexpr double LATITUDE = 30.0444;
constexpr double LONGITUDE = 31.2357;
constexpr uint8_t OLED_ADDRESS = 0x3C;
constexpr int SDA_PIN = 21;
constexpr int SCL_PIN = 22;
// ====================================================================

constexpr uint32_t REFRESH_MS = 10UL * 60 * 1000;
constexpr uint32_t NETWORK_RETRY_MS = 30UL * 1000;
constexpr uint32_t WIFI_WAIT_MS = 15UL * 1000;
constexpr uint32_t SCREEN_MS = 4UL * 1000;  // how long one screen stays up

Adafruit_SSD1306 oled(128, 64, &Wire, -1);
bool oledReady = false;
uint32_t nextUpdate = 0;

// One reading from the API. NAN or -1 means the field did not arrive.
struct Reading {
  float tempC = NAN;
  float feelsC = NAN;
  float precipMm = NAN;
  float pressureHpa = NAN;
  float windKmh = NAN;
  float gustKmh = NAN;
  int humidityPct = -1;
  int cloudPct = -1;
  int windDirDeg = -1;
  int weatherCode = -1;
};

constexpr uint8_t SCREEN_COUNT = 5;
Reading reading;
bool haveReading = false;  // true while the rotating screens are valid
uint8_t screenIndex = 0;
uint32_t nextScreenAt = 0;

// The default GFX font is 6 pixels wide at size 1, so 21 chars fit a line.
void printClipped(const char *text, uint8_t maxChars) {
  for (uint8_t i = 0; i < maxChars && text[i]; ++i) {
    const uint8_t c = static_cast<uint8_t>(text[i]);
    oled.write(c >= 32 && c <= 126 ? c : '?');
  }
}

void printShort(const char *text) { printClipped(text, 21); }

bool isNumber(JsonVariantConst value) {
  return value.is<float>() || value.is<int>();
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

// 0 degrees is north, 90 east, and so on.
const char *compassLabel(int degrees) {
  static const char *const kPoints[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
  const int d = ((degrees % 360) + 360) % 360;
  return kPoints[((d + 22) / 45) % 8];
}

// City on the left, screen number on the right, rule under both.
void drawHeader() {
  char page[8];
  snprintf(page, sizeof(page), "%u/%u", screenIndex + 1, SCREEN_COUNT);
  oled.setTextSize(1);
  oled.setCursor(0, 0);
  printClipped(DISPLAY_CITY, 15);
  oled.setCursor(128 - static_cast<int>(strlen(page)) * 6, 0);
  oled.print(page);
  oled.drawFastHLine(0, 10, 128, SSD1306_WHITE);
}

// Small label, big value, small detail line.
void drawPair(const char *label, const char *value, const char *detail) {
  oled.clearDisplay();
  drawHeader();
  oled.setTextSize(1);
  oled.setCursor(0, 13);
  printShort(label);
  oled.setTextSize(2);
  oled.setCursor(0, 25);
  printClipped(value, 10);
  oled.setTextSize(1);
  oled.setCursor(0, 51);
  printShort(detail);
  oled.display();
}

// 1/5: the original screen, big temperature and the condition.
void drawTemperature() {
  char value[16];
  if (isnan(reading.tempC)) {
    snprintf(value, sizeof(value), "--");
  } else {
    snprintf(value, sizeof(value), "%.1f C", reading.tempC);
  }
  oled.clearDisplay();
  drawHeader();
  oled.setTextSize(2);
  oled.setCursor(0, 22);
  printClipped(value, 10);
  oled.setTextSize(1);
  oled.setCursor(0, 50);
  printShort(weatherLabel(reading.weatherCode));
  oled.display();
}

// 2/5: feels like, plus humidity.
void drawFeelsLike() {
  char value[16];
  char detail[24];
  if (isnan(reading.feelsC)) {
    snprintf(value, sizeof(value), "--");
  } else {
    snprintf(value, sizeof(value), "%.1f C", reading.feelsC);
  }
  if (reading.humidityPct < 0) {
    snprintf(detail, sizeof(detail), "Humidity --");
  } else {
    snprintf(detail, sizeof(detail), "Humidity %d%%", reading.humidityPct);
  }
  drawPair("Feels like", value, detail);
}

// 3/5: precipitation, plus cloud cover.
void drawRain() {
  char value[16];
  char detail[24];
  if (isnan(reading.precipMm)) {
    snprintf(value, sizeof(value), "--");
  } else {
    snprintf(value, sizeof(value), "%.1f mm", reading.precipMm);
  }
  if (reading.cloudPct < 0) {
    snprintf(detail, sizeof(detail), "Cloud cover --");
  } else {
    snprintf(detail, sizeof(detail), "Cloud cover %d%%", reading.cloudPct);
  }
  drawPair("Precipitation", value, detail);
}

// 4/5: wind speed, plus where it comes from and the gusts.
void drawWind() {
  char value[16];
  char detail[24];
  if (isnan(reading.windKmh)) {
    snprintf(value, sizeof(value), "--");
  } else {
    snprintf(value, sizeof(value), "%.0f km/h", reading.windKmh);
  }
  if (reading.windDirDeg < 0) {
    snprintf(detail, sizeof(detail), "Direction --");
  } else if (isnan(reading.gustKmh)) {
    snprintf(detail, sizeof(detail), "%s %d", compassLabel(reading.windDirDeg),
             reading.windDirDeg);
  } else {
    snprintf(detail, sizeof(detail), "%s %d, gust %.0f", compassLabel(reading.windDirDeg),
             reading.windDirDeg, reading.gustKmh);
  }
  drawPair("Wind", value, detail);
}

// 5/5: air pressure at sea level.
void drawPressure() {
  char value[16];
  if (isnan(reading.pressureHpa)) {
    snprintf(value, sizeof(value), "--");
  } else {
    snprintf(value, sizeof(value), "%.0f hPa", reading.pressureHpa);
  }
  drawPair("Pressure", value, "Sea level");
}

void drawScreen(uint8_t index) {
  if (!oledReady) return;
  switch (index) {
    case 0: drawTemperature(); break;
    case 1: drawFeelsLike(); break;
    case 2: drawRain(); break;
    case 3: drawWind(); break;
    default: drawPressure(); break;
  }
}

// Errors own the display until a new reading arrives, so rotation stops here.
void showMessage(const char *title, const char *line, const char *hint) {
  Serial.println(title);
  Serial.println(line);
  haveReading = false;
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

// Missing fields print as -- so the Serial log matches the OLED.
void logFloat(float value, int decimals) {
  if (isnan(value)) {
    Serial.print(F("--"));
  } else {
    Serial.print(value, decimals);
  }
}

void logInt(int value) {
  if (value < 0) {
    Serial.print(F("--"));
  } else {
    Serial.print(value);
  }
}

void logReading() {
  Serial.print(DISPLAY_CITY);
  Serial.print(F(": "));
  logFloat(reading.tempC, 1);
  Serial.print(F(" C, "));
  Serial.print(weatherLabel(reading.weatherCode));
  Serial.print(F(" | feels "));
  logFloat(reading.feelsC, 1);
  Serial.print(F(" C | humidity "));
  logInt(reading.humidityPct);
  Serial.print(F("% | rain "));
  logFloat(reading.precipMm, 1);
  Serial.print(F(" mm | cloud "));
  logInt(reading.cloudPct);
  Serial.print(F("% | "));
  logFloat(reading.pressureHpa, 0);
  Serial.print(F(" hPa | wind "));
  logFloat(reading.windKmh, 0);
  Serial.print(F(" km/h "));
  if (reading.windDirDeg < 0) {
    Serial.print(F("--"));
  } else {
    Serial.print(compassLabel(reading.windDirDeg));
    Serial.print(F(" "));
    Serial.print(reading.windDirDeg);
  }
  Serial.print(F(" | gust "));
  logFloat(reading.gustKmh, 0);
  Serial.println();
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
  url += F("&current=temperature_2m,weather_code,apparent_temperature");
  url += F(",relative_humidity_2m,precipitation,cloud_cover,pressure_msl");
  url += F(",wind_speed_10m,wind_direction_10m,wind_gusts_10m");
  url += F("&temperature_unit=celsius&wind_speed_unit=kmh&precipitation_unit=mm");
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

  // Retain only the fields the OLED draws, not the full response body.
  JsonDocument filter;
  filter["current"]["temperature_2m"] = true;
  filter["current"]["weather_code"] = true;
  filter["current"]["apparent_temperature"] = true;
  filter["current"]["relative_humidity_2m"] = true;
  filter["current"]["precipitation"] = true;
  filter["current"]["cloud_cover"] = true;
  filter["current"]["pressure_msl"] = true;
  filter["current"]["wind_speed_10m"] = true;
  filter["current"]["wind_direction_10m"] = true;
  filter["current"]["wind_gusts_10m"] = true;
  JsonDocument weather;
  const DeserializationError err = deserializeJson(
      weather, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (err) {
    Serial.println(err.c_str());
    showMessage("Weather unavailable", "Invalid API response", "Retry in 10 min");
    return REFRESH_MS;
  }
  const JsonVariantConst current = weather["current"];
  const JsonVariantConst temp = current["temperature_2m"];
  const JsonVariantConst codeValue = current["weather_code"];
  if (!isNumber(temp) || !isfinite(temp.as<float>()) || !codeValue.is<int>()) {
    showMessage("Weather unavailable", "Missing weather data", "Retry in 10 min");
    return REFRESH_MS;
  }

  // Temperature and the weather code are required; the rest show "--" if absent.
  reading.tempC = temp.as<float>();
  reading.weatherCode = codeValue.as<int>();
  const JsonVariantConst feels = current["apparent_temperature"];
  reading.feelsC = isNumber(feels) ? feels.as<float>() : NAN;
  const JsonVariantConst rain = current["precipitation"];
  reading.precipMm = isNumber(rain) ? rain.as<float>() : NAN;
  const JsonVariantConst pressure = current["pressure_msl"];
  reading.pressureHpa = isNumber(pressure) ? pressure.as<float>() : NAN;
  const JsonVariantConst wind = current["wind_speed_10m"];
  reading.windKmh = isNumber(wind) ? wind.as<float>() : NAN;
  const JsonVariantConst gust = current["wind_gusts_10m"];
  reading.gustKmh = isNumber(gust) ? gust.as<float>() : NAN;
  const JsonVariantConst humidity = current["relative_humidity_2m"];
  reading.humidityPct = isNumber(humidity) ? static_cast<int>(lroundf(humidity.as<float>())) : -1;
  const JsonVariantConst cloud = current["cloud_cover"];
  reading.cloudPct = isNumber(cloud) ? static_cast<int>(lroundf(cloud.as<float>())) : -1;
  const JsonVariantConst direction = current["wind_direction_10m"];
  reading.windDirDeg = isNumber(direction) ? static_cast<int>(lroundf(direction.as<float>())) : -1;

  logReading();
  haveReading = true;
  screenIndex = 0;
  drawScreen(screenIndex);
  nextScreenAt = millis() + SCREEN_MS;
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
  // Rotate only while a real reading is on screen: errors stay put.
  if (haveReading && static_cast<int32_t>(millis() - nextScreenAt) >= 0) {
    screenIndex = (screenIndex + 1) % SCREEN_COUNT;
    drawScreen(screenIndex);
    nextScreenAt = millis() + SCREEN_MS;
  }
  delay(50);
}
