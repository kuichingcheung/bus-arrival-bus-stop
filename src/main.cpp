#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

// Edit these before flashing. While the SSID is still the placeholder, the
// panel shows a setup screen and does not join a network.
static const char* WIFI_SSID = "YOUR_WIFI_SSID";
static const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

static const uint32_t REFRESH_MS = 45000;
static const uint32_t WIFI_RETRY_MS = 10000;
static const long SOON_SECONDS = 300;
static const time_t CLOCK_EPOCH_MIN = 1700000000;  // Nov 2023

// 52X / 61M / 53 towards Kowloon and Tsuen Wan stop at 黃金泳灘 (TM312).
// Checked against the KMB route-stop and ETA feeds on 2026-11-07:
//   971554761E4413EF  TM312  outbound  旺角 / 荔景 / 荃灣
//   813A44129E51981F  TM221  inbound   元朗 (53) / 屯門   <-- 53 uses this
//   F9D89A6B45DFD0A0  legacy name, not on these three routes
// The other two ids stay as fallbacks if KMB renumbers the pole.
static const char* const KMB_STOPS[] = {
    "971554761E4413EF",
    "813A44129E51981F",
    "F9D89A6B45DFD0A0",
};
static constexpr int KMB_STOP_COUNT = 3;

// MTR bus getSchedule does not include stop names. These ids are the
// 黃金泳灘 pole for the requested direction (MTR data dictionary + the
// live feed on 2026-11-07). D-side is the return towards 富泰 / 屯門站.
//   K51-D100   大欖 -> 富泰,     lineRef K51_TL_FT
//   K51A-D080  掃管笏 -> 富泰   (route was unpublished that evening)
//   K53-D060   circular, after 掃管笏, heading back to 屯門站
static const char* MTR_URL = "https://rt.data.gov.hk/v1/transport/mtr/bus/getSchedule";

enum class Source : uint8_t { Kmb, Mtr };

struct RouteDef {
  Source source;
  const char* code;
  const char* destKey;
  const char* mtrStopId;
  const char* mtrDestToken;
  uint16_t color;
};

enum class Fetch : int8_t { Network = -1, Empty = 0, WrongDest = 1, Ready = 2 };

enum class LinkState : uint8_t { Connecting, Syncing, Loading, Live, Failed, Offline, Setup };

struct RouteState {
  char timeA[8];
  char timeB[8];
  time_t etaA;
  time_t etaB;
  char note[24];
  bool soon;
  bool haveTimes;
  uint8_t stopIndex;
  uint8_t serviceType;
  bool pinned;
};

constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

constexpr uint16_t COL_HEADER = rgb565(12, 52, 84);
constexpr uint16_t COL_KMB = rgb565(186, 22, 36);
constexpr uint16_t COL_MTR = rgb565(12, 74, 130);
constexpr uint16_t COL_ROW = rgb565(255, 252, 248);
constexpr uint16_t COL_ROW_ALT = rgb565(244, 239, 228);
constexpr uint16_t COL_TEXT = rgb565(24, 32, 42);
constexpr uint16_t COL_MUTED = rgb565(120, 124, 132);
constexpr uint16_t COL_SOON = rgb565(186, 84, 8);
constexpr uint16_t COL_LINE = rgb565(214, 206, 192);
constexpr uint16_t COL_DOT_OK = rgb565(46, 168, 96);
constexpr uint16_t COL_DOT_WAIT = rgb565(214, 150, 28);
constexpr uint16_t COL_DOT_BAD = rgb565(196, 52, 48);

constexpr int SCREEN_W = 240;
constexpr int SCREEN_H = 320;
constexpr int HEADER_H = 38;
constexpr int ROW_H = 47;
constexpr int BADGE_X = 8;
constexpr int BADGE_W = 46;
constexpr int LABEL_X = 72;
constexpr int TIME2_X = 150;

static const RouteDef DEFS[] = {
    {Source::Kmb, "52X", "旺角", nullptr, nullptr, COL_KMB},
    {Source::Kmb, "61M", "荔景", nullptr, nullptr, COL_KMB},
    {Source::Kmb, "53", "元朗", nullptr, nullptr, COL_KMB},
    {Source::Mtr, "K51", nullptr, "K51-D100", "FT", COL_MTR},
    {Source::Mtr, "K53", nullptr, "K53-D060", nullptr, COL_MTR},
    {Source::Mtr, "K51A", nullptr, "K51A-D080", "FT", COL_MTR},
};
static constexpr int ROUTE_COUNT = sizeof(DEFS) / sizeof(DEFS[0]);
static_assert(ROUTE_COUNT == 6, "six routes");
static_assert(HEADER_H + ROW_H * ROUTE_COUNT == SCREEN_H, "rows fill the panel");

static TFT_eSPI tft;
static TFT_eSprite frame(&tft);
static bool frameOk = false;
static RouteState state[ROUTE_COUNT];
static LinkState linkState = LinkState::Connecting;
static char updatedAt[8] = "--:--";
static char weatherDate[11] = "--";
static char weatherWeek[4] = "";
static char weatherTemp[8] = "--C";
static char weatherSky[32] = "--";
static bool wxFine = false;
static bool wxRain = false;
static bool wxCloud = false;
static bool wxHot = false;
static bool wxCold = false;
static uint32_t nextRefresh = 0;
static uint32_t lastWifiAttempt = 0;
static bool clockStarted = false;
static bool wasOnline = false;
static time_t fallbackUtc = 0;
static uint32_t fallbackMs = 0;

class PsramAllocator : public ArduinoJson::Allocator {
 public:
  void* allocate(size_t size) override {
    void* block = nullptr;
    if (psramFound()) {
      block = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!block) block = malloc(size);
    return block;
  }

  void deallocate(void* pointer) override { free(pointer); }

  void* reallocate(void* pointer, size_t newSize) override {
    if (!pointer) return allocate(newSize);
    if (newSize == 0) {
      free(pointer);
      return nullptr;
    }
    void* block = nullptr;
    if (psramFound()) {
      block = heap_caps_realloc(pointer, newSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!block) block = realloc(pointer, newSize);
    return block;
  }
};

static PsramAllocator& allocator() {
  static PsramAllocator alloc;
  return alloc;
}

static JsonDocument& json() {
  static JsonDocument doc(&allocator());
  return doc;
}

static JsonDocument& mtrFilter() {
  static JsonDocument filter(&allocator());
  static bool ready = false;
  if (!ready) {
    filter["status"] = true;
    filter["routeStatusTime"] = true;
    filter["routeStatusRemarkTitle"] = true;
    filter["busStop"][0]["busStopId"] = true;
    filter["busStop"][0]["busStopRemark"] = true;
    filter["busStop"][0]["busStopStatusRemarkTitle"] = true;
    filter["busStop"][0]["busStopStatusRemarkContent"] = true;
    filter["busStop"][0]["isSuspended"] = true;
    filter["busStop"][0]["bus"][0]["arrivalTimeText"] = true;
    filter["busStop"][0]["bus"][0]["arrivalTimeInSecond"] = true;
    filter["busStop"][0]["bus"][0]["lineRef"] = true;
    ready = true;
  }
  return filter;
}

static bool wifiUnconfigured() { return strcmp(WIFI_SSID, "YOUR_WIFI_SSID") == 0; }

static bool readDigits(const char* text, int count, int& out) {
  int value = 0;
  for (int i = 0; i < count; ++i) {
    if (text[i] < '0' || text[i] > '9') return false;
    value = value * 10 + (text[i] - '0');
  }
  out = value;
  return true;
}

// Howard Hinnant's civil-from-days, signed throughout so month arithmetic
// cannot wrap the way an unsigned mix would.
static int daysFromCivil(int year, int month, int day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = (unsigned)(year - era * 400);
  const int monthPrime = month > 2 ? month - 3 : month + 9;
  const unsigned doy = (153 * monthPrime + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int)doe - 719468;
}

static time_t utcFromCivil(int year, int month, int day, int hour, int minute, int second, int offsetMin) {
  const int days = daysFromCivil(year, month, day);
  const int64_t utc = (int64_t)days * 86400LL + hour * 3600LL + minute * 60LL + second -
                      (int64_t)offsetMin * 60LL;
  return (time_t)utc;
}

static bool isoToParts(const char* text, char hhmm[8], time_t* utcOut) {
  if (!text || strlen(text) < 19) return false;
  if (text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' || text[16] != ':') {
    return false;
  }
  int year, month, day, hour, minute, second;
  if (!readDigits(text, 4, year) || !readDigits(text + 5, 2, month) || !readDigits(text + 8, 2, day) ||
      !readDigits(text + 11, 2, hour) || !readDigits(text + 14, 2, minute) ||
      !readDigits(text + 17, 2, second)) {
    return false;
  }
  if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) {
    return false;
  }
  int offsetMin = 8 * 60;
  if (strlen(text) >= 25 && (text[19] == '+' || text[19] == '-') && text[22] == ':') {
    int offsetHour = 0;
    int offsetMinute = 0;
    if (readDigits(text + 20, 2, offsetHour) && readDigits(text + 23, 2, offsetMinute)) {
      offsetMin = (text[19] == '-' ? -1 : 1) * (offsetHour * 60 + offsetMinute);
    }
  }
  if (hhmm) {
    hhmm[0] = text[11];
    hhmm[1] = text[12];
    hhmm[2] = ':';
    hhmm[3] = text[14];
    hhmm[4] = text[15];
    hhmm[5] = '\0';
  }
  if (utcOut) *utcOut = utcFromCivil(year, month, day, hour, minute, second, offsetMin);
  return true;
}

static bool parseMtrClock(const char* text, time_t& utc) {
  // "2026/11/07 22:22" is Hong Kong local time, minute precision.
  if (!text || strlen(text) < 16) return false;
  if (text[4] != '/' || text[7] != '/' || text[10] != ' ' || text[13] != ':') return false;
  int year, month, day, hour, minute;
  if (!readDigits(text, 4, year) || !readDigits(text + 5, 2, month) || !readDigits(text + 8, 2, day) ||
      !readDigits(text + 11, 2, hour) || !readDigits(text + 14, 2, minute)) {
    return false;
  }
  utc = utcFromCivil(year, month, day, hour, minute, 0, 8 * 60);
  return true;
}

static void noteUtc(time_t utc) {
  if (utc < CLOCK_EPOCH_MIN) return;
  fallbackUtc = utc;
  fallbackMs = millis();
}

static time_t nowUtc() {
  const time_t now = time(nullptr);
  if (now > CLOCK_EPOCH_MIN) return now;
  if (fallbackUtc > CLOCK_EPOCH_MIN) {
    return fallbackUtc + (time_t)((millis() - fallbackMs) / 1000UL);
  }
  return 0;
}

static void formatHkt(time_t utc, char out[8]) {
  if (utc <= 0) {
    strcpy(out, "--:--");
    return;
  }
  int64_t minutes = ((int64_t)utc + 8 * 3600) / 60;
  int dayMin = (int)(minutes % 1440);
  if (dayMin < 0) dayMin += 1440;
  const int hour = dayMin / 60;
  const int minute = dayMin % 60;
  out[0] = (char)('0' + hour / 10);
  out[1] = (char)('0' + hour % 10);
  out[2] = ':';
  out[3] = (char)('0' + minute / 10);
  out[4] = (char)('0' + minute % 10);
  out[5] = '\0';
}

static void stampUpdate() {
  const time_t now = nowUtc();
  if (now > 0) formatHkt(now, updatedAt);
}

static void selfCheckClock() {
  char hhmm[8] = {};
  time_t utc = 0;
  const bool ok = isoToParts("2026-11-07T22:37:57+08:00", hhmm, &utc);
  if (!ok || utc != (time_t)1794062277 || strcmp(hhmm, "22:37") != 0) {
    Serial.printf("[clock] self-check failed utc=%ld text=%s\n", (long)utc, hhmm);
  } else {
    Serial.println("[clock] self-check ok");
  }
}

static void setNote(RouteState& route, const char* note) {
  snprintf(route.note, sizeof(route.note), "%s", note);
  route.haveTimes = false;
  route.soon = false;
  route.etaA = 0;
  route.etaB = 0;
  snprintf(route.timeA, sizeof(route.timeA), "--:--");
  snprintf(route.timeB, sizeof(route.timeB), "--:--");
}

static void setTimes(RouteState& route, const char* first, time_t etaA, const char* second, time_t etaB,
                     bool soon) {
  snprintf(route.timeA, sizeof(route.timeA), "%s", first);
  snprintf(route.timeB, sizeof(route.timeB), "%s", (second && second[0]) ? second : "--:--");
  route.etaA = etaA;
  route.etaB = etaB;
  route.note[0] = '\0';
  route.haveTimes = true;
  route.soon = soon;
}

static void formatIn(time_t eta, char out[16]) {
  const time_t now = nowUtc();
  if (eta <= 0 || now <= 0) {
    strcpy(out, "-- mins");
    return;
  }
  long delta = (long)(eta - now);
  if (delta < 0) delta = 0;
  // Whole minutes, same as the operator text ("3 分鐘" is 197 seconds).
  // Rounding up held each minute about 30 seconds too long.
  long mins = delta / 60;
  if (mins > 999) mins = 999;
  snprintf(out, 16, "%ld mins", mins);
}

static void failRoute(RouteState& route) {
  if (route.haveTimes) return;
  if (strcmp(route.note, "....") == 0) setNote(route, "NONE");
}

static void initStates() {
  for (int i = 0; i < ROUTE_COUNT; ++i) {
    state[i].stopIndex = 0;
    state[i].serviceType = 1;
    state[i].pinned = false;
    setNote(state[i], "....");
  }
}

static void composeSky() {
  const char* words[5];
  int count = 0;
  if (wxFine) words[count++] = "SUNNY";
  if (wxRain) words[count++] = "RAIN";
  if (wxCloud) words[count++] = "CLOUD";
  if (wxHot) words[count++] = "HOT";
  if (wxCold) words[count++] = "COLD";
  if (count == 0) {
    strcpy(weatherSky, "--");
    return;
  }
  weatherSky[0] = '\0';
  for (int i = 0; i < count; ++i) {
    if (i > 0) strcat(weatherSky, " ");
    strcat(weatherSky, words[i]);
  }
}

static void noteIcon(int icon) {
  switch (icon) {
    case 50:
    case 51:
    case 52:
    case 70:
    case 71:
    case 72:
    case 73:
    case 74:
    case 75:
    case 77:
      wxFine = true;
      break;
    case 53:
    case 54:
      wxFine = true;
      wxRain = true;
      break;
    case 60:
    case 61:
    case 76:
      wxCloud = true;
      break;
    case 62:
    case 63:
    case 64:
    case 65:
      wxRain = true;
      break;
    case 90:
      wxHot = true;
      break;
    case 93:
      wxCold = true;
      break;
    default:
      break;
  }
}

static uint16_t statusColor(LinkState status) {
  switch (status) {
    case LinkState::Live:
      return COL_DOT_OK;
    case LinkState::Failed:
    case LinkState::Offline:
      return COL_DOT_BAD;
    default:
      return COL_DOT_WAIT;
  }
}

static void drawHeader(TFT_eSPI& gfx) {
  gfx.fillRect(0, 0, SCREEN_W, HEADER_H, COL_HEADER);
  gfx.setTextFont(2);
  gfx.setTextDatum(TL_DATUM);
  gfx.setTextColor(TFT_WHITE);
  gfx.drawString(weatherDate, 6, 2);
  if (weatherWeek[0]) gfx.drawString(weatherWeek, 6 + gfx.textWidth(weatherDate) + 6, 2);

  const int timeW = gfx.textWidth(updatedAt);
  const int clockX = SCREEN_W - 6 - timeW;
  gfx.fillCircle(clockX - 10, 10, 4, statusColor(linkState));
  gfx.drawString(updatedAt, clockX, 2);

  gfx.drawString(weatherTemp, 6, 18);
  gfx.drawString(weatherSky, 6 + gfx.textWidth(weatherTemp) + 8, 18);
}

static void drawHelp(TFT_eSPI& gfx) {
  gfx.fillRect(0, 0, SCREEN_W, SCREEN_H, COL_ROW_ALT);
  drawHeader(gfx);
  gfx.setTextDatum(TC_DATUM);
  gfx.setTextFont(2);
  gfx.setTextColor(COL_TEXT);
  gfx.drawString("Set WiFi in", SCREEN_W / 2, 78);
  gfx.setTextColor(COL_MTR);
  gfx.drawString("src/main.cpp", SCREEN_W / 2, 110);
  gfx.drawString("WIFI_SSID", SCREEN_W / 2, 156);
  gfx.drawString("WIFI_PASSWORD", SCREEN_W / 2, 202);
  gfx.setTextFont(2);
  gfx.setTextColor(COL_TEXT);
  gfx.drawString("Then upload", SCREEN_W / 2, 258);
  gfx.setTextDatum(TL_DATUM);
}

static void drawBoard(TFT_eSPI& gfx) {
  for (int i = 0; i < ROUTE_COUNT; ++i) {
    const RouteDef& def = DEFS[i];
    const RouteState& route = state[i];
    const int y = HEADER_H + i * ROW_H;
    const uint16_t background = (i % 2 == 0) ? COL_ROW : COL_ROW_ALT;
    gfx.fillRect(0, y, SCREEN_W, ROW_H, background);
    gfx.fillRect(0, y, 5, ROW_H, def.color);
    const int badgeY = y + (ROW_H - 18) / 2;
    gfx.fillRoundRect(BADGE_X, badgeY, BADGE_W, 18, 4, def.color);

    gfx.setTextDatum(MC_DATUM);
    gfx.setTextFont(2);
    gfx.setTextColor(TFT_WHITE);
    gfx.drawString(def.code, BADGE_X + BADGE_W / 2, badgeY + 9);

    gfx.setTextDatum(TL_DATUM);
    if (!route.haveTimes) {
      gfx.setTextFont(2);
      gfx.setTextColor(COL_MUTED);
      gfx.drawString(route.note[0] ? route.note : "NONE", LABEL_X, y + (ROW_H - 16) / 2);
    } else {
      char mins[16];
      const int textY = y + (ROW_H - 16) / 2;
      formatIn(route.etaA, mins);
      gfx.setTextFont(2);
      gfx.setTextColor(route.soon ? COL_SOON : COL_TEXT);
      gfx.drawString(mins, LABEL_X, textY);
      if (route.etaB > 0) {
        formatIn(route.etaB, mins);
        gfx.setTextColor(COL_TEXT);
        gfx.drawString(mins, TIME2_X, textY);
      }
    }
    gfx.drawFastHLine(0, y + ROW_H - 1, SCREEN_W, COL_LINE);
  }
  drawHeader(gfx);
}

static void render() {
  if (frameOk) {
    if (wifiUnconfigured()) drawHelp(frame);
    else drawBoard(frame);
    frame.pushSprite(0, 0);
  } else if (wifiUnconfigured()) {
    drawHelp(tft);
  } else {
    drawBoard(tft);
  }
}

static void initDisplay() {
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, TFT_BACKLIGHT_ON);
  tft.init();
  tft.setRotation(0);
  tft.fillScreen(TFT_BLACK);
  frame.setColorDepth(16);
  frameOk = frame.createSprite(SCREEN_W, SCREEN_H) != nullptr;
  Serial.printf("[TFT] %dx%d rotation %d sprite %s\n", tft.width(), tft.height(), tft.getRotation(),
                frameOk ? "on" : "off");
}

static void configureHttp(HTTPClient& http) {
  http.setTimeout(5000);
  http.setConnectTimeout(4000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setReuse(false);
  http.setUserAgent("GoldenBeachETA/1.0");
}

static bool loadJson(HTTPClient& http, bool filter, size_t cap) {
  const int length = http.getSize();
  if (length == 0 || length > (int)cap) {
    Serial.printf("[HTTP] rejected size %d\n", length);
    return false;
  }
  WiFiClient* stream = http.getStreamPtr();
  if (!stream) return false;

  uint8_t* buffer = nullptr;
  if (psramFound()) {
    buffer = (uint8_t*)heap_caps_malloc(cap + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  // Keep the large MTR payload out of internal RAM; WiFi needs that heap.
  if (!buffer && cap <= 16384) buffer = (uint8_t*)malloc(cap + 1);
  if (!buffer) {
    Serial.println("[HTTP] no buffer");
    return false;
  }

  size_t filled = 0;
  const uint32_t started = millis();
  uint32_t lastByte = started;
  while (filled < cap && millis() - started < 6000) {
    const int available = stream->available();
    if (available > 0) {
      size_t want = (size_t)available;
      if (want > cap - filled) want = cap - filled;
      const int got = stream->read(buffer + filled, want);
      if (got > 0) {
        filled += (size_t)got;
        lastByte = millis();
        if (length > 0 && filled >= (size_t)length) break;
      }
    } else if (!stream->connected()) {
      break;
    } else if (length < 0 && filled > 0 && millis() - lastByte > 250) {
      break;
    } else {
      delay(1);
    }
  }
  buffer[filled] = 0;

  json().clear();
  DeserializationError error;
  if (filter) {
    error = deserializeJson(json(), buffer, DeserializationOption::Filter(mtrFilter()),
                            DeserializationOption::NestingLimit(16));
  } else {
    error = deserializeJson(json(), buffer, DeserializationOption::NestingLimit(16));
  }
  free(buffer);
  if (error) {
    Serial.printf("[HTTP] JSON %s after %u bytes\n", error.c_str(), (unsigned)filled);
    return false;
  }
  return filled > 0;
}

static bool getJson(const char* url, size_t cap = 12288, bool secure = false) {
  WiFiClient plain;
  WiFiClientSecure tls;
  if (secure) {
    tls.setInsecure();
    tls.setTimeout(8);
    tls.setHandshakeTimeout(8);
  } else {
    plain.setTimeout(8);
  }
  HTTPClient http;
  configureHttp(http);
  const bool begun = secure ? http.begin(tls, url) : http.begin(plain, url);
  if (!begun) {
    Serial.println("[HTTP] GET begin failed");
    return false;
  }
  if (secure) http.addHeader("Accept-Encoding", "identity");
  const int code = http.GET();
  bool ok = false;
  if (code == HTTP_CODE_OK && secure) {
    // getString decodes chunked HTTPS bodies. The raw stream does not.
    String body = http.getString();
    json().clear();
    const DeserializationError error =
        deserializeJson(json(), body, DeserializationOption::NestingLimit(16));
    if (error) {
      Serial.printf("[HTTP] JSON %s after %u bytes\n", error.c_str(), (unsigned)body.length());
    } else {
      ok = body.length() > 0;
    }
  } else if (code == HTTP_CODE_OK) {
    ok = loadJson(http, false, cap);
  } else {
    Serial.printf("[HTTP] GET %d\n", code);
  }
  http.end();
  return ok;
}

static const char* HKO_NOW =
    "https://data.weather.gov.hk/weatherAPI/opendata/weather.php?dataType=rhrread&lang=en";
static const char* HKO_WARN =
    "https://data.weather.gov.hk/weatherAPI/opendata/weather.php?dataType=warnsum&lang=en";

static int placeTemp(JsonArray data, const char* place) {
  for (JsonVariant item : data) {
    const char* name = item["place"] | "";
    if (!name || strcmp(name, place) != 0) continue;
    const int value = item["value"] | -999;
    if (value != -999) return value;
  }
  return -999;
}

static void copyObsDate(const char* iso) {
  if (!iso || strlen(iso) < 10 || iso[4] != '-' || iso[7] != '-') return;
  memcpy(weatherDate, iso, 10);
  weatherDate[10] = '\0';
  int year = 0, month = 0, day = 0;
  if (!readDigits(iso, 4, year) || !readDigits(iso + 5, 2, month) || !readDigits(iso + 8, 2, day)) return;
  // 1970-01-01 was a Thursday, so day 0 shifted by 4 lands on Sunday.
  static const char* names[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
  int index = (daysFromCivil(year, month, day) + 4) % 7;
  if (index < 0) index += 7;
  memcpy(weatherWeek, names[index], 4);
}

static void applyRhr() {
  wxFine = false;
  wxRain = false;
  wxCloud = false;
  wxHot = false;
  wxCold = false;
  for (JsonVariant icon : json()["icon"].as<JsonArray>()) noteIcon(icon | -1);
  copyObsDate(json()["updateTime"] | "");
  JsonArray temps = json()["temperature"]["data"].as<JsonArray>();
  int value = placeTemp(temps, "Tuen Mun");
  if (value == -999) value = placeTemp(temps, "Hong Kong Observatory");
  if (value == -999 && temps.size() > 0) value = temps[0]["value"] | -999;
  if (value != -999) snprintf(weatherTemp, sizeof(weatherTemp), "%dC", value);
  composeSky();
  Serial.printf("[WX] %s %s %s %s\n", weatherDate, weatherWeek, weatherTemp, weatherSky);
}

static bool warningActive(JsonObject item) {
  if (item.isNull()) return false;
  const char* action = item["actionCode"] | "";
  return action[0] != '\0' && strcmp(action, "CANCEL") != 0;
}

static void applyWarn() {
  if (warningActive(json()["WHOT"].as<JsonObject>())) wxHot = true;
  if (warningActive(json()["WCOLD"].as<JsonObject>())) wxCold = true;
  composeSky();
  Serial.printf("[WX] sky %s\n", weatherSky);
}

static void fetchWeather() {
  if (!getJson(HKO_NOW, 32768, true)) {
    Serial.println("[WX] current report failed");
    return;
  }
  applyRhr();
  if (!getJson(HKO_WARN, 8192, true)) {
    Serial.println("[WX] warnings failed");
    return;
  }
  applyWarn();
}

static bool postJson(const char* url, const char* body) {
  // setInsecure is deliberate. The payload is public ETA data, and a
  // certificate check fails whenever the clock is not set yet.
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(8);
  client.setHandshakeTimeout(8);
  HTTPClient http;
  configureHttp(http);
  if (!http.begin(client, url)) {
    Serial.println("[HTTP] POST begin failed");
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  const int code = http.POST(String(body));
  bool ok = false;
  if (code == HTTP_CODE_OK) ok = loadJson(http, true, 120000);
  else Serial.printf("[HTTP] POST %d\n", code);
  http.end();
  return ok;
}

static Fetch applyKmb(const RouteDef& def, RouteState& route) {
  JsonArray data = json()["data"].as<JsonArray>();
  time_t generatedUtc = 0;
  if (isoToParts(json()["generated_timestamp"] | "", nullptr, &generatedUtc)) noteUtc(generatedUtc);

  struct Hit {
    time_t epoch;
    char text[8];
    bool soon;
  };
  Hit hits[6];
  int count = 0;
  bool matched = false;
  bool tailGone = false;
  const time_t now = nowUtc();

  for (JsonVariant item : data) {
    JsonObject row = item.as<JsonObject>();
    const char* dest = row["dest_tc"] | "";
    if (!dest || !strstr(dest, def.destKey)) continue;
    matched = true;
    const char* remark = row["rmk_tc"] | "";
    if (remark && strstr(remark, "尾班")) tailGone = true;
    if (!row["eta"].is<const char*>()) continue;
    char text[8] = {};
    time_t epoch = 0;
    if (!isoToParts(row["eta"].as<const char*>(), text, &epoch)) continue;
    if (now > 0 && epoch + 90 < now) continue;
    if (count < 6) {
      hits[count].epoch = epoch;
      memcpy(hits[count].text, text, sizeof(hits[count].text));
      hits[count].soon = now > 0 && epoch + 30 >= now && (epoch - now) <= SOON_SECONDS;
      ++count;
    }
  }

  if (!matched) return data.size() == 0 ? Fetch::Empty : Fetch::WrongDest;

  for (int i = 1; i < count; ++i) {
    const Hit key = hits[i];
    int j = i;
    while (j > 0 && hits[j - 1].epoch > key.epoch) {
      hits[j] = hits[j - 1];
      --j;
    }
    hits[j] = key;
  }

  if (count == 0) {
    setNote(route, tailGone ? "ENDED" : "NONE");
    Serial.printf("[KMB] %s %s\n", def.code, route.note);
    return Fetch::Ready;
  }
  setTimes(route, hits[0].text, hits[0].epoch, count > 1 ? hits[1].text : "--:--",
           count > 1 ? hits[1].epoch : 0, hits[0].soon);
  Serial.printf("[KMB] %s %s %s\n", def.code, route.timeA, route.timeB);
  return Fetch::Ready;
}

static bool fetchKmb(int index) {
  const RouteDef& def = DEFS[index];
  RouteState& route = state[index];

  auto once = [&](int stopIndex, int service) -> Fetch {
    char url[160];
    snprintf(url, sizeof(url), "http://data.etabus.gov.hk/v1/transport/kmb/eta/%s/%s/%d",
             KMB_STOPS[stopIndex], def.code, service);
    if (!getJson(url)) return Fetch::Network;
    return applyKmb(def, route);
  };

  if (route.pinned) {
    const Fetch got = once(route.stopIndex, route.serviceType);
    if (got == Fetch::Ready) return true;
    if (got == Fetch::Network) {
      failRoute(route);
      return false;
    }
    if (got == Fetch::Empty) {
      setNote(route, "NONE");
      return true;
    }
    route.pinned = false;
  }

  for (int stopIndex = 0; stopIndex < KMB_STOP_COUNT; ++stopIndex) {
    for (int service = 1; service <= 3; ++service) {
      const Fetch got = once(stopIndex, service);
      if (got == Fetch::Network) {
        failRoute(route);
        return false;
      }
      if (got == Fetch::Ready) {
        route.pinned = true;
        route.stopIndex = (uint8_t)stopIndex;
        route.serviceType = (uint8_t)service;
        Serial.printf("[KMB] %s using %s service %d\n", def.code, KMB_STOPS[stopIndex], service);
        return true;
      }
    }
  }
  setNote(route, "NONE");
  return true;
}

static bool jsonHas(JsonObject object, const char* needle) {
  if (object.isNull() || !needle) return false;
  for (JsonPair pair : object) {
    if (!pair.value().is<const char*>()) continue;
    const char* text = pair.value().as<const char*>();
    if (text && strstr(text, needle)) return true;
  }
  return false;
}

static bool stopSuspended(JsonObject stop) {
  JsonVariant flag = stop["isSuspended"];
  if (flag.is<const char*>()) {
    const char* text = flag.as<const char*>();
    return text && strcmp(text, "1") == 0;
  }
  if (flag.is<int>()) return flag.as<int>() == 1;
  return false;
}

static bool destinationToken(const char* lineRef, const char* token) {
  if (!token || !token[0] || !lineRef || !lineRef[0]) return false;
  const char* last = lineRef;
  for (const char* cursor = lineRef; *cursor; ++cursor) {
    if (*cursor == '_') last = cursor + 1;
  }
  return strcmp(last, token) == 0;
}

static bool readSeconds(JsonVariant value, long& out) {
  if (value.is<const char*>()) {
    const char* text = value.as<const char*>();
    if (!text || !text[0]) return false;
    char* end = nullptr;
    const long parsed = strtol(text, &end, 10);
    if (end == text) return false;
    out = parsed;
    return true;
  }
  if (value.is<int>() || value.is<long>()) {
    out = value.as<long>();
    return true;
  }
  return false;
}

static bool minutesFromText(const char* text, long& seconds) {
  if (!text) return false;
  while (*text == ' ') ++text;
  if (*text < '0' || *text > '9') return false;
  long minutes = 0;
  while (*text >= '0' && *text <= '9') {
    minutes = minutes * 10 + (*text - '0');
    ++text;
  }
  while (*text == ' ') ++text;
  if (strncmp(text, "分鐘", strlen("分鐘")) != 0) return false;
  seconds = minutes * 60;
  return true;
}

static bool textDeparted(const char* text) {
  return text && (strstr(text, "已離開") || strstr(text, "已离开") || strstr(text, "Depart"));
}

static bool textArriving(const char* text) { return text && strstr(text, "即將"); }

static JsonObject findMtrStop(JsonArray stops, const char* preferred) {
  JsonObject exact;
  JsonObject namedReturn;
  JsonObject namedAny;
  for (JsonVariant item : stops) {
    JsonObject stop = item.as<JsonObject>();
    const char* id = stop["busStopId"] | "";
    if (preferred && id && strcmp(id, preferred) == 0 && exact.isNull()) exact = stop;
    if (!jsonHas(stop, "黃金")) continue;
    if (namedAny.isNull()) namedAny = stop;
    if (namedReturn.isNull() && id && strstr(id, "-D")) namedReturn = stop;
  }
  if (!exact.isNull()) return exact;
  if (!namedReturn.isNull()) return namedReturn;
  return namedAny;
}

static bool fetchMtr(int index) {
  const RouteDef& def = DEFS[index];
  RouteState& route = state[index];
  char body[64];
  snprintf(body, sizeof(body), "{\"language\":\"zh\",\"routeName\":\"%s\"}", def.code);
  if (!postJson(MTR_URL, body)) {
    failRoute(route);
    return false;
  }

  time_t clock = 0;
  if (parseMtrClock(json()["routeStatusTime"] | "", clock)) noteUtc(clock);

  JsonArray stops = json()["busStop"].as<JsonArray>();
  if (stops.size() == 0) {
    setNote(route, "NONE");
    Serial.printf("[MTR] %s no stops (%s)\n", def.code, (const char*)(json()["routeStatusRemarkTitle"] | ""));
    return true;
  }

  JsonObject stop = findMtrStop(stops, def.mtrStopId);
  if (stop.isNull()) {
    setNote(route, "NONE");
    Serial.printf("[MTR] %s stop %s missing\n", def.code, def.mtrStopId);
    return true;
  }
  if (stopSuspended(stop)) {
    setNote(route, "STOP");
    Serial.printf("[MTR] %s suspended\n", def.code);
    return true;
  }

  JsonArray buses = stop["bus"].as<JsonArray>();
  bool tokenSeen = false;
  if (def.mtrDestToken && def.mtrDestToken[0]) {
    for (JsonVariant item : buses) {
      if (destinationToken(item["lineRef"] | "", def.mtrDestToken)) tokenSeen = true;
    }
  }

  long seconds[8];
  int count = 0;
  for (JsonVariant item : buses) {
    if (count >= 8) break;
    JsonObject bus = item.as<JsonObject>();
    const char* lineRef = bus["lineRef"] | "";
    if (tokenSeen && !destinationToken(lineRef, def.mtrDestToken)) continue;
    const char* arrivalText = bus["arrivalTimeText"] | "";
    if (textDeparted(arrivalText)) continue;
    long sec = 0;
    bool haveSec = readSeconds(bus["arrivalTimeInSecond"], sec);
    if (haveSec && (sec < 0 || sec > 4 * 3600)) continue;
    if (!haveSec) haveSec = minutesFromText(arrivalText, sec);
    if (!haveSec && textArriving(arrivalText)) {
      sec = 0;
      haveSec = true;
    }
    if (!haveSec) continue;
    seconds[count++] = sec;
  }

  for (int i = 1; i < count; ++i) {
    const long key = seconds[i];
    int j = i;
    while (j > 0 && seconds[j - 1] > key) {
      seconds[j] = seconds[j - 1];
      --j;
    }
    seconds[j] = key;
  }

  if (count == 0) {
    setNote(route, "NONE");
    Serial.printf("[MTR] %s %s empty\n", def.code, (const char*)(stop["busStopId"] | ""));
    return true;
  }

  const time_t base = nowUtc();
  if (base <= 0) {
    setNote(route, "WAIT");
    Serial.printf("[MTR] %s waiting for clock\n", def.code);
    return true;
  }
  char first[8];
  char second[8];
  const time_t etaA = base + seconds[0];
  const time_t etaB = count > 1 ? base + seconds[1] : 0;
  formatHkt(etaA, first);
  if (etaB > 0) formatHkt(etaB, second);
  else strcpy(second, "--:--");
  setTimes(route, first, etaA, second, etaB, seconds[0] <= SOON_SECONDS);
  Serial.printf("[MTR] %s %s -> %s %s\n", def.code, (const char*)(stop["busStopId"] | ""), route.timeA,
                route.timeB);
  return true;
}

static bool refreshAll() {
  fetchWeather();
  bool any = false;
  for (int i = 0; i < ROUTE_COUNT; ++i) {
    if (WiFi.status() != WL_CONNECTED) {
      failRoute(state[i]);
      continue;
    }
    const bool ok = DEFS[i].source == Source::Kmb ? fetchKmb(i) : fetchMtr(i);
    any = any || ok;
    delay(40);
  }
  Serial.printf("[mem] heap %lu psram %lu\n", (unsigned long)ESP.getFreeHeap(),
                (unsigned long)ESP.getFreePsram());
  return any;
}

static void startWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(WIFI_PS_NONE);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.setHostname("golden-beach");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiAttempt = millis();
  Serial.printf("[WiFi] joining %s\n", WIFI_SSID);
}

static void ensureWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  if (lastWifiAttempt != 0 && millis() - lastWifiAttempt < WIFI_RETRY_MS) return;
  Serial.println("[WiFi] reconnect");
  WiFi.disconnect(false, false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiAttempt = millis();
}

static void startClock() {
  setenv("TZ", "HKT-8", 1);
  tzset();
  configTime(0, 0, "hk.pool.ntp.org", "pool.ntp.org", "time.google.com");
}

static bool waitForClock(uint32_t budgetMs) {
  const uint32_t started = millis();
  while (millis() - started < budgetMs) {
    if (time(nullptr) > CLOCK_EPOCH_MIN) return true;
    delay(200);
  }
  return time(nullptr) > CLOCK_EPOCH_MIN;
}

static bool waitForWifi(uint32_t budgetMs) {
  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < budgetMs) delay(250);
  return WiFi.status() == WL_CONNECTED;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("[boot] golden beach");
  selfCheckClock();
  initStates();
  initDisplay();

  if (wifiUnconfigured()) {
    linkState = LinkState::Setup;
    render();
    Serial.println("[WiFi] set WIFI_SSID and WIFI_PASSWORD in src/main.cpp");
    return;
  }

  linkState = LinkState::Connecting;
  render();
  startWifi();
  if (!waitForWifi(20000)) {
    linkState = LinkState::Offline;
    render();
    nextRefresh = millis() + 5000;
    Serial.println("[WiFi] still down");
    return;
  }
  wasOnline = true;
  Serial.printf("[WiFi] %s\n", WiFi.localIP().toString().c_str());

  startClock();
  clockStarted = true;
  linkState = LinkState::Syncing;
  render();
  Serial.printf("[clock] ntp %s\n", waitForClock(8000) ? "locked" : "using API time");

  linkState = LinkState::Loading;
  render();
  const bool any = refreshAll();
  if (any) {
    linkState = LinkState::Live;
    stampUpdate();
  } else {
    linkState = LinkState::Failed;
  }
  render();
  nextRefresh = millis() + REFRESH_MS;
}

void loop() {
  static uint32_t lastPaint = 0;
  if (millis() - lastPaint >= 1000) {
    render();
    lastPaint = millis();
  }

  if (wifiUnconfigured()) {
    delay(1000);
    return;
  }

  const bool online = WiFi.status() == WL_CONNECTED;
  if (!online) {
    ensureWiFi();
    if (wasOnline || (linkState != LinkState::Offline && linkState != LinkState::Connecting)) {
      wasOnline = false;
      linkState = LinkState::Offline;
      render();
    }
  } else if (!wasOnline) {
    wasOnline = true;
    if (!clockStarted) {
      startClock();
      clockStarted = true;
    }
    nextRefresh = millis();
  }

  if ((int32_t)(millis() - nextRefresh) < 0) {
    delay(50);
    return;
  }

  if (!online) {
    linkState = LinkState::Offline;
    render();
    nextRefresh = millis() + 5000;
    return;
  }

  const uint32_t started = millis();
  const bool any = refreshAll();
  if (any) {
    linkState = LinkState::Live;
    stampUpdate();
  } else {
    linkState = LinkState::Failed;
  }
  render();
  const uint32_t elapsed = millis() - started;
  nextRefresh = millis() + (elapsed >= REFRESH_MS ? 1000 : REFRESH_MS - elapsed);
}
