#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LovyanGFX.hpp>
#include <time.h>
#include <esp_ota_ops.h>
#include <vector>

// ==========================================
// 1. WIFI CREDENTIALS (EDIT THESE)
// ==========================================
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

// ==========================================
// 2. FREENOVE FNK0104S HARDWARE CONFIG
// ==========================================
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST7796  _panel_instance;
  lgfx::Bus_SPI       _bus_instance;
  lgfx::Light_PWM     _light_instance;
  lgfx::Touch_FT5x06  _touch_instance;

public:
  LGFX(void) {
    {
      auto cfg = _bus_instance.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read  = 16000000;
      cfg.spi_3wire  = false;
      cfg.use_lock   = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = 12;
      cfg.pin_mosi = 11;
      cfg.pin_miso = 13;
      cfg.pin_dc   = 46;
      _bus_instance.config(cfg);
      _panel_instance.setBus(&_bus_instance);
    }
    {
      auto cfg = _panel_instance.config();
      cfg.pin_cs           = 10;
      cfg.pin_rst          = -1;
      cfg.pin_busy         = -1;
      cfg.panel_width      = 320;
      cfg.panel_height     = 480;
      cfg.offset_x         = 0;
      cfg.offset_y         = 0;
      cfg.offset_rotation  = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits  = 1;
      cfg.readable         = true;
      cfg.invert           = true;
      cfg.rgb_order        = false; // BGR
      cfg.dlen_16bit       = false;
      cfg.bus_shared       = true;
      _panel_instance.config(cfg);
    }
    {
      auto cfg = _light_instance.config();
      cfg.pin_bl = 45;
      cfg.invert = false;
      cfg.freq   = 44100;
      cfg.pwm_channel = 7;
      _light_instance.config(cfg);
      _panel_instance.setLight(&_light_instance);
    }
    {
      auto cfg = _touch_instance.config();
      cfg.x_min      = 0;
      cfg.x_max      = 319;
      cfg.y_min      = 0;
      cfg.y_max      = 479;
      cfg.pin_int    = 17;
      cfg.pin_rst    = 18;
      cfg.bus_shared = false;
      cfg.offset_rotation = 0;
      cfg.i2c_port   = 1;
      cfg.i2c_addr   = 0x38;
      cfg.pin_sda    = 16;
      cfg.pin_scl    = 15;
      cfg.freq       = 400000;
      _touch_instance.config(cfg);
      _panel_instance.setTouch(&_touch_instance);
    }
    setPanel(&_panel_instance);
  }
};

LGFX tft;
LGFX_Sprite canvas(&tft); // Off-screen buffer for flicker-free animation
Preferences prefs;

// ==========================================
// 3. APP STATE & DATA STRUCTURES
// ==========================================
enum ScreenMode { MODE_WEATHER, MODE_CLOCK, MODE_CITY_MENU, MODE_KEYBOARD };
ScreenMode currentMode = MODE_WEATHER;

struct City {
  String name;
  float lat;
  float lon;
  long utcOffsetSec;
};

std::vector<City> cities;
int currentCityIdx = 0;
bool useFahrenheit = false;

float currentTempC = 15.0;
int weatherCode = 61; // Default: Raining
String weatherDesc = "Raining";

unsigned long lastSwitchTime = 0;
unsigned long lastWeatherFetch = 0;
const unsigned long SWITCH_INTERVAL_MS = 10000; // 10 seconds
const unsigned long WEATHER_INTERVAL_MS = 600000; // 10 mins

// Keyboard state
String inputBuffer = "";
String statusMsg = "";

// Particle animation for weather backgrounds
struct Particle { float x, y, speed, len; };
Particle drops[45];

// ==========================================
// 4. WEATHER & GEOCODING (OPEN-METEO API)
// ==========================================
String decodeWeatherCode(int code) {
  if (code == 0) return "Clear Sky";
  if (code >= 1 && code <= 3) return "Cloudy";
  if (code == 45 || code == 48) return "Foggy";
  if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return "Raining";
  if ((code >= 71 && code <= 77) || code == 85 || code == 86) return "Snowing";
  if (code >= 95) return "Thunderstorm";
  return "Overcast";
}

void saveCities() {
  prefs.begin("weatherapp", false);
  prefs.putInt("count", cities.size());
  prefs.putInt("idx", currentCityIdx);
  prefs.putBool("fahr", useFahrenheit);
  for (int i = 0; i < (int)cities.size(); i++) {
    prefs.putString(("n" + String(i)).c_str(), cities[i].name);
    prefs.putFloat(("la" + String(i)).c_str(), cities[i].lat);
    prefs.putFloat(("lo" + String(i)).c_str(), cities[i].lon);
  }
  prefs.end();
}

void loadCities() {
  prefs.begin("weatherapp", true);
  int count = prefs.getInt("count", 0);
  currentCityIdx = prefs.getInt("idx", 0);
  useFahrenheit = prefs.getBool("fahr", false);
  if (count == 0) {
    // Default cities starting with Ripon
    cities.push_back({"Ripon", 54.1355, -1.5210, 0});
    cities.push_back({"London", 51.5072, -0.1276, 0});
    cities.push_back({"New York", 40.7128, -74.0060, -18000});
  } else {
    for (int i = 0; i < count; i++) {
      City c;
      c.name = prefs.getString(("n" + String(i)).c_str(), "Ripon");
      c.lat  = prefs.getFloat(("la" + String(i)).c_str(), 54.1355);
      c.lon  = prefs.getFloat(("lo" + String(i)).c_str(), -1.5210);
      c.utcOffsetSec = 0;
      cities.push_back(c);
    }
  }
  prefs.end();
  if (currentCityIdx >= (int)cities.size()) currentCityIdx = 0;
}

void fetchWeather() {
  if (WiFi.status() != WL_CONNECTED || cities.empty()) return;
  City &c = cities[currentCityIdx];

  HTTPClient http;
  String host = "open-meteo.com";
  String path = "/v1/forecast?latitude=" + String(c.lat, 4) +
                "&longitude=" + String(c.lon, 4) +
                "&current=temperature_2m,weather_code&timezone=auto";
  http.begin(host, 80, path);
  int httpCode = http.GET();
  if (httpCode == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      currentTempC = doc["current"]["temperature_2m"] | 15.0;
      weatherCode  = doc["current"]["weather_code"] | 0;
      c.utcOffsetSec = doc["utc_offset_seconds"] | 0;
      weatherDesc  = decodeWeatherCode(weatherCode);
      configTime(c.utcOffsetSec, 0, "pool.ntp.org", "time.nist.gov");
    }
  }
  http.end();
  lastWeatherFetch = millis();
}

bool addCityByName(String cityName) {
  if (WiFi.status() != WL_CONNECTED) return false;
  String encoded = cityName;
  encoded.replace(" ", "%20");

  HTTPClient http;
  String host = "open-meteo.com";
  String path = "/v1/search?name=" + encoded + "&count=1&language=en&format=json";
  http.begin(host, 80, path);
  int code = http.GET();
  bool success = false;

  if (code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString()) && doc["results"].size() > 0) {
      City nc;
      nc.name = doc["results"][0]["name"].as<String>();
      nc.lat  = doc["results"][0]["latitude"].as<float>();
      nc.lon  = doc["results"][0]["longitude"].as<float>();
      nc.utcOffsetSec = 0;
      cities.push_back(nc);
      currentCityIdx = cities.size() - 1;
      saveCities();
      fetchWeather();
      success = true;
    }
  }
  http.end();
  return success;
}

void exitToLauncher() {
  const esp_partition_t* ota0 = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
  if (ota0 != NULL) {
    esp_ota_set_boot_partition(ota0);
  }
  ESP.restart();
}

// ==========================================
// 5. DRAWING: WEATHER SCREEN
// ==========================================
void drawWeatherBackground() {
  bool isRain  = (weatherDesc == "Raining" || weatherDesc == "Thunderstorm");
  bool isSnow  = (weatherDesc == "Snowing");
  bool isClear = (weatherDesc == "Clear Sky");

  // Sky Gradient
  for (int y = 0; y < 320; y++) {
    uint16_t col;
    if (isClear) {
      col = canvas.color565(15, 75 + (y / 4), 165 + (y / 4)); // Deep blue sunny sky
    } else if (isRain) {
      col = canvas.color565(18, 28, 42 + (y / 12)); // Moody slate rain sky
    } else if (isSnow) {
      col = canvas.color565(35, 48, 68); // Crisp winter blue-grey
    } else {
      col = canvas.color565(45, 55, 70); // Overcast / cloudy
    }
    canvas.drawFastHLine(0, y, 480, col);
  }

  // Atmospheric Weather Elements
  if (isClear) {
    // Glowing Sun in top-left
    canvas.fillCircle(75, 70, 48, canvas.color565(255, 190, 40));
    canvas.fillCircle(75, 70, 36, canvas.color565(255, 235, 110));
  } else if (isRain) {
    for (int i = 0; i < 45; i++) {
      canvas.drawLine((int)drops[i].x, (int)drops[i].y, (int)drops[i].x - 3, (int)(drops[i].y + drops[i].len), canvas.color565(120, 175, 235));
      drops[i].y += drops[i].speed;
      drops[i].x -= 1.2;
      if (drops[i].y > 320) { drops[i].y = -15; drops[i].x = random(0, 500); }
    }
  } else if (isSnow) {
    for (int i = 0; i < 45; i++) {
      canvas.fillCircle((int)drops[i].x, (int)drops[i].y, 2, TFT_WHITE);
      drops[i].y += drops[i].speed * 0.45;
      drops[i].x += sin(drops[i].y * 0.05);
      if (drops[i].y > 320) { drops[i].y = -10; drops[i].x = random(0, 480); }
    }
  } else {
    // Soft drifting clouds
    uint16_t cloudCol = canvas.color565(85, 98, 115);
    canvas.fillCircle(110, 75, 32, cloudCol);
    canvas.fillCircle(145, 70, 40, cloudCol);
    canvas.fillCircle(180, 78, 30, cloudCol);
    canvas.fillCircle(340, 95, 28, cloudCol);
    canvas.fillCircle(370, 90, 34, cloudCol);
  }
}

void drawWeatherScreen() {
  drawWeatherBackground();

  // Top-right subtle touch pills: [Cities] [C -> F] [Exit]
  canvas.fillRoundRect(265, 12, 85, 30, 8, canvas.color565(30, 40, 55));
  canvas.setTextColor(TFT_WHITE);
  canvas.setTextDatum(MC_DATUM);
  canvas.setFont(&fonts::Font2);
  canvas.drawString("Cities", 307, 27);

  canvas.fillRoundRect(358, 12, 52, 30, 8, canvas.color565(30, 40, 55));
  canvas.drawString(useFahrenheit ? "F -> C" : "C -> F", 384, 27);

  canvas.fillRoundRect(418, 12, 50, 30, 8, canvas.color565(120, 35, 35));
  canvas.drawString("Exit", 443, 27);

  // Main Centered Layout: City -> Temp -> Condition
  canvas.setTextDatum(MC_DATUM);

  // City Name
  canvas.setFont(&fonts::FreeSansBold24pt7b);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(cities[currentCityIdx].name, 240, 95);

  // Temperature
  float dispTemp = useFahrenheit ? (currentTempC * 9.0 / 5.0 + 32.0) : currentTempC;
  String tempStr = String((int)round(dispTemp)) + (useFahrenheit ? " F" : " C");
  canvas.setFont(&fonts::FreeSansBold24pt7b);
  canvas.setTextSize(1.6);
  canvas.setTextColor(canvas.color565(255, 230, 120));
  canvas.drawString(tempStr, 240, 175);
  canvas.setTextSize(1.0);

  // Condition Text (e.g., "Raining")
  canvas.setFont(&fonts::FreeSans18pt7b);
  canvas.setTextColor(canvas.color565(220, 235, 250));
  canvas.drawString(weatherDesc, 240, 250);

  // 10-second countdown progress bar at bottom
  float progress = (float)(millis() - lastSwitchTime) / SWITCH_INTERVAL_MS;
  int barW = constrain((int)(480 * (1.0 - progress)), 0, 480);
  canvas.fillRect(0, 316, barW, 4, canvas.color565(130, 200, 255));
}

// ==========================================
// 6. DRAWING: MECHANICAL FLIP CLOCK (10:30 STYLE)
// ==========================================
void drawFlipCard(int x, int y, int w, int h, const char* twoDigits) {
  // Stacked lower flip-card edges (3D depth effect at bottom)
  canvas.fillRoundRect(x + 4, y + 10, w - 8, h, 14, canvas.color565(12, 12, 14));
  canvas.drawRoundRect(x + 4, y + 10, w - 8, h, 14, canvas.color565(35, 35, 40));
  canvas.fillRoundRect(x + 2, y + 5, w - 4, h, 14, canvas.color565(18, 18, 20));
  canvas.drawRoundRect(x + 2, y + 5, w - 4, h, 14, canvas.color565(45, 45, 50));

  // Main dark charcoal card body
  canvas.fillRoundRect(x, y, w, h, 14, canvas.color565(24, 24, 27));
  canvas.drawRoundRect(x, y, w, h, 14, canvas.color565(58, 58, 64));

  // Large crisp off-white digits centered on the card
  canvas.setTextDatum(MC_DATUM);
  canvas.setFont(&fonts::FreeSansBold24pt7b);
  canvas.setTextSize(2.6);
  canvas.setTextColor(canvas.color565(235, 235, 232));
  canvas.drawString(twoDigits, x + (w / 2), y + (h / 2) - 2);
  canvas.setTextSize(1.0);

  // Horizontal split seam across the middle of the flip card
  int midY = y + (h / 2);
  canvas.fillRect(x + 2, midY - 2, w - 4, 4, TFT_BLACK);
  canvas.drawFastHLine(x + 2, midY + 2, w - 4, canvas.color565(48, 48, 54));

  // Left and right mechanical hinges
  canvas.fillRoundRect(x - 4, midY - 14, 8, 28, 3, canvas.color565(12, 12, 14));
  canvas.drawRoundRect(x - 4, midY - 14, 8, 28, 3, canvas.color565(65, 65, 72));
  canvas.fillRoundRect(x + w - 4, midY - 14, 8, 28, 3, canvas.color565(12, 12, 14));
  canvas.drawRoundRect(x + w - 4, midY - 14, 8, 28, 3, canvas.color565(65, 65, 72));
}

void drawClockScreen() {
  canvas.fillScreen(TFT_BLACK);

  // Subtle dark rounded bezel frame
  canvas.fillRoundRect(10, 6, 460, 278, 28, canvas.color565(14, 14, 16));
  canvas.drawRoundRect(10, 6, 460, 278, 28, canvas.color565(32, 32, 36));

  // Subtle outer perimeter tick marks (amber at 12/3/6/9, dim grey elsewhere)
  int cx = 240, cy = 145;
  for (int i = 0; i < 36; i++) {
    float rad = (i * 10) * DEG_TO_RAD;
    bool cardinal = (i % 9 == 0);
    int r1 = cardinal ? 124 : 127;
    int r2 = 133;
    int x1 = cx + cos(rad) * r1 * 1.62;
    int y1 = cy + sin(rad) * r1;
    int x2 = cx + cos(rad) * r2 * 1.62;
    int y2 = cy + sin(rad) * r2;
    uint16_t tickCol = cardinal ? canvas.color565(235, 195, 125) : canvas.color565(55, 50, 42);
    canvas.drawLine(x1, y1, x2, y2, tickCol);
  }

  struct tm timeinfo;
  int hour = 10, minute = 30, second = 0;
  char dateBuf[32] = "Sun, Dec 27";
  if (getLocalTime(&timeinfo, 10)) {
    hour   = timeinfo.tm_hour;
    minute = timeinfo.tm_min;
    second = timeinfo.tm_sec;
    strftime(dateBuf, sizeof(dateBuf), "%a, %b %d", &timeinfo);
  }

  char hourStr[4], minStr[4];
  sprintf(hourStr, "%02d", hour);
  sprintf(minStr, "%02d", minute);

  // Left (Hours) and Right (Minutes) Flip Cards
  drawFlipCard(42, 38, 174, 204, hourStr);
  drawFlipCard(264, 38, 174, 204, minStr);

  // Glowing warm-white blinking colon dots in center
  bool blinkOn = (second % 2 == 0);
  uint16_t glowCol = blinkOn ? canvas.color565(255, 225, 165) : canvas.color565(90, 75, 50);
  uint16_t coreCol = blinkOn ? TFT_WHITE : canvas.color565(130, 115, 85);

  canvas.fillCircle(240, 118, 9, canvas.color565(60, 48, 28));
  canvas.fillCircle(240, 118, 6, glowCol);
  canvas.fillCircle(240, 118, 3, coreCol);

  canvas.fillCircle(240, 164, 9, canvas.color565(60, 48, 28));
  canvas.fillCircle(240, 164, 6, glowCol);
  canvas.fillCircle(240, 164, 3, coreCol);

  // Date & City cleanly centered underneath the flip clock
  canvas.setTextDatum(MC_DATUM);
  canvas.setFont(&fonts::FreeSans12pt7b);
  canvas.setTextColor(canvas.color565(175, 180, 190));
  String subInfo = String(dateBuf) + "   |   " + cities[currentCityIdx].name;
  canvas.drawString(subInfo, 240, 301);
}

// ==========================================
// 7. DRAWING: CITY MENU & TOUCH KEYBOARD
// ==========================================
void drawCityMenu() {
  canvas.fillScreen(canvas.color565(18, 22, 30));
  canvas.setTextDatum(MC_DATUM);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString("Select or Add City", 240, 26);

  int maxShow = min((int)cities.size(), 5);
  for (int i = 0; i < maxShow; i++) {
    int y = 55 + i * 40;
    uint16_t boxCol = (i == currentCityIdx) ? canvas.color565(35, 110, 175) : canvas.color565(38, 45, 58);
    canvas.fillRoundRect(40, y, 400, 34, 8, boxCol);
    canvas.setFont(&fonts::FreeSans12pt7b);
    canvas.drawString(cities[i].name, 240, y + 17);
  }

  // Bottom Buttons: [+ Add City] and [Back]
  canvas.fillRoundRect(40, 268, 190, 38, 8, canvas.color565(35, 135, 75));
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.drawString("+ Add City", 135, 287);

  canvas.fillRoundRect(250, 268, 190, 38, 8, canvas.color565(90, 95, 105));
  canvas.drawString("Back", 345, 287);
}

const char* kbRows[3] = { "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" };

void drawKeyboard() {
  canvas.fillScreen(canvas.color565(18, 22, 30));
  canvas.setTextDatum(MC_DATUM);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(canvas.color565(180, 200, 220));
  canvas.drawString(statusMsg.length() ? statusMsg : "Type city name & tap OK:", 240, 16);

  // Input Box
  canvas.fillRoundRect(30, 32, 420, 42, 8, TFT_BLACK);
  canvas.drawRoundRect(30, 32, 420, 42, 8, canvas.color565(80, 170, 240));
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(inputBuffer + "_", 240, 53);

  // Keys
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  for (int r = 0; r < 3; r++) {
    int len = strlen(kbRows[r]);
    int startX = (480 - len * 45) / 2;
    for (int c = 0; c < len; c++) {
      int kx = startX + c * 45;
      int ky = 88 + r * 54;
      canvas.fillRoundRect(kx, ky, 41, 46, 6, canvas.color565(45, 55, 70));
      canvas.drawString(String(kbRows[r][c]), kx + 20, ky + 23);
    }
  }

  // Bottom Row: [DEL] [SPACE] [BACK] [OK]
  canvas.fillRoundRect(15, 255, 85, 48, 6, canvas.color565(150, 55, 55));
  canvas.drawString("DEL", 57, 279);

  canvas.fillRoundRect(110, 255, 140, 48, 6, canvas.color565(45, 55, 70));
  canvas.drawString("SPACE", 180, 279);

  canvas.fillRoundRect(260, 255, 100, 48, 6, canvas.color565(90, 95, 105));
  canvas.drawString("BACK", 310, 279);

  canvas.fillRoundRect(370, 255, 95, 48, 6, canvas.color565(35, 140, 80));
  canvas.drawString("OK", 417, 279);
}

// ==========================================
// 8. TOUCH HANDLING
// ==========================================
void handleTouch() {
  uint16_t tx, ty;
  if (!tft.getTouch(&tx, &ty)) return;
  delay(180); // Simple debounce

  if (currentMode == MODE_WEATHER) {
    if (ty <= 50 && tx >= 260 && tx <= 352) {
      currentMode = MODE_CITY_MENU;
      return;
    }
    if (ty <= 50 && tx >= 355 && tx <= 412) {
      useFahrenheit = !useFahrenheit;
      saveCities();
      return;
    }
    if (ty <= 50 && tx >= 415) {
      exitToLauncher();
      return;
    }
    // Tapping anywhere else swaps immediately to clock
    currentMode = MODE_CLOCK;
    lastSwitchTime = millis();
  }
  else if (currentMode == MODE_CLOCK) {
    // Tapping clock returns immediately to weather
    currentMode = MODE_WEATHER;
    lastSwitchTime = millis();
  }
  else if (currentMode == MODE_CITY_MENU) {
    int maxShow = min((int)cities.size(), 5);
    for (int i = 0; i < maxShow; i++) {
      int y = 55 + i * 40;
      if (ty >= y && ty <= y + 34 && tx >= 40 && tx <= 440) {
        currentCityIdx = i;
        saveCities();
        fetchWeather();
        currentMode = MODE_WEATHER;
        lastSwitchTime = millis();
        return;
      }
    }
    if (ty >= 265 && tx >= 40 && tx <= 230) {
      inputBuffer = "";
      statusMsg = "";
      currentMode = MODE_KEYBOARD;
    } else if (ty >= 265 && tx >= 250) {
      currentMode = MODE_WEATHER;
      lastSwitchTime = millis();
    }
  }
  else if (currentMode == MODE_KEYBOARD) {
    for (int r = 0; r < 3; r++) {
      int len = strlen(kbRows[r]);
      int startX = (480 - len * 45) / 2;
      int ky = 88 + r * 54;
      if (ty >= ky && ty <= ky + 46) {
        for (int c = 0; c < len; c++) {
          int kx = startX + c * 45;
          if (tx >= kx && tx <= kx + 41 && inputBuffer.length() < 18) {
            inputBuffer += kbRows[r][c];
            return;
          }
        }
      }
    }
    if (ty >= 255) {
      if (tx < 105 && inputBuffer.length() > 0) {
        inputBuffer.remove(inputBuffer.length() - 1);
      } else if (tx >= 105 && tx < 255 && inputBuffer.length() < 18) {
        inputBuffer += " ";
      } else if (tx >= 255 && tx < 365) {
        currentMode = MODE_CITY_MENU;
      } else if (tx >= 365 && inputBuffer.length() > 1) {
        statusMsg = "Searching city...";
        drawKeyboard();
        canvas.pushSprite(0, 0);
        if (addCityByName(inputBuffer)) {
          currentMode = MODE_WEATHER;
          lastSwitchTime = millis();
        } else {
          statusMsg = "City not found! Try again.";
        }
      }
    }
  }
}

// ==========================================
// 9. SETUP & MAIN LOOP
// ==========================================
void setup() {
  tft.init();
  tft.setRotation(1); // Landscape 480x320
  tft.setBrightness(220);

  canvas.setColorDepth(16);
  canvas.createSprite(480, 320);

  for (int i = 0; i < 45; i++) {
    drops[i] = { (float)random(0, 480), (float)random(0, 320), (float)random(7, 14), (float)random(10, 18) };
  }

  loadCities();

  canvas.fillScreen(TFT_BLACK);
  canvas.setTextDatum(MC_DATUM);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString("Connecting to Wi-Fi...", 240, 160);
  canvas.pushSprite(0, 0);

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 25) {
    delay(400);
    tries++;
  }

  fetchWeather();
  lastSwitchTime = millis();
}

void loop() {
  handleTouch();

  // Auto-switch between Weather and Clock every 10 seconds
  if ((currentMode == MODE_WEATHER || currentMode == MODE_CLOCK) &&
      (millis() - lastSwitchTime >= SWITCH_INTERVAL_MS)) {
    currentMode = (currentMode == MODE_WEATHER) ? MODE_CLOCK : MODE_WEATHER;
    lastSwitchTime = millis();
  }

  // Refresh weather every 10 minutes
  if (millis() - lastWeatherFetch >= WEATHER_INTERVAL_MS) {
    fetchWeather();
  }

  if (currentMode == MODE_WEATHER) drawWeatherScreen();
  else if (currentMode == MODE_CLOCK) drawClockScreen();
  else if (currentMode == MODE_CITY_MENU) drawCityMenu();
  else if (currentMode == MODE_KEYBOARD) drawKeyboard();

  canvas.pushSprite(0, 0);
  delay(25);
}
