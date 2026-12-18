#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <TFT_eSPI.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <lvgl.h>
#include <lwip/dns.h>
#include <time.h>

#include "background_image.h"

namespace {

constexpr uint32_t weatherRefreshMs = 30UL * 60UL * 1000UL;
constexpr uint32_t weatherRetryMs = 60UL * 1000UL;
constexpr uint32_t dashboardTextColor = 0x000000;
constexpr uint16_t displayWidth = 480;
constexpr uint16_t displayHeight = 320;
constexpr uint8_t backlightPin = 27;
constexpr uint8_t backlightChannel = 7;
constexpr uint16_t lvglBufferRows = 20;
constexpr uint16_t touchPressureThreshold = 120;
constexpr uint32_t dashboardTouchCooldownMs = 300;
constexpr uint16_t keyboardHeight = 160;
constexpr char reminderStartTime[] = "04:00";
constexpr uint8_t maxAppointments = 12;
constexpr uint8_t maxReminders = 8;
constexpr uint8_t maxDashboardReminders = 2;
constexpr uint8_t maxWifiNetworks = 16;
constexpr uint8_t maxWeatherLocationSuggestions = 4;
constexpr uint32_t locationSuggestionDebounceMs = 600;

struct Appointment {
  String date;
  String time;
  String title;
};

enum class ReminderRepeat : uint8_t { Daily, Weekly, Monthly };

struct Reminder {
  String title;
  ReminderRepeat repeat;
  uint8_t repeatDay;
  String dismissedDate;
};

struct WeatherLocationSuggestion {
  String name;
  String admin1;
  String country;
  float latitude;
  float longitude;
};

Preferences preferences;
TFT_eSPI tft;
lv_color_t *displayBuffer = nullptr;
uint16_t touchCalibration[] = {245, 3664, 259, 3471, 7};
Appointment appointments[maxAppointments];
Reminder reminders[maxReminders];
String wifiNames[maxWifiNetworks];
String wifiLabels[maxWifiNetworks];
uint8_t wifiNetworkCount = 0;
String selectedSsid;
String weatherLocation;
String weatherLocationQuery;
String weatherSummary = "Wetter noch nicht geladen";
String lastError;
float weatherLatitude = 0;
float weatherLongitude = 0;
int32_t weatherUtcOffsetSeconds = 3600;
float currentTemperature = NAN;
int currentWeatherCode = -1;
uint32_t lastWeatherFetchMs = 0;
uint32_t lastUiRefreshMs = 0;
uint32_t wifiConnectStartedMs = 0;
bool weatherFetchFailed = false;
bool weatherBlockedOnCurrentWifi = false;
bool hasWeatherLocation = false;
bool connectingToWifi = false;
bool pageUsesBackgroundImage = false;
uint32_t lastDashboardActionMs = 0;
portMUX_TYPE dnsCallbackMux = portMUX_INITIALIZER_UNLOCKED;
char dnsCallbackHost[254] = {};
bool dnsCallbackActive = false;
bool dnsCallbackComplete = false;
bool dnsCallbackSucceeded = false;
uint32_t dnsCallbackAddress = 0;

lv_obj_t *currentScreen = nullptr;
lv_obj_t *clockLabel = nullptr;
String lastDisplayedClockTime;
lv_obj_t *dateLabel = nullptr;
lv_obj_t *weatherLabel = nullptr;
lv_obj_t *weatherLocationLabel = nullptr;
lv_obj_t *weatherTempLabel = nullptr;
lv_obj_t *agendaLabel = nullptr;
lv_obj_t *statusLabel = nullptr;
lv_obj_t *calendarEventsPane = nullptr;
lv_obj_t *reminderPanel = nullptr;
lv_obj_t *titleArea = nullptr;
lv_obj_t *dateArea = nullptr;
lv_obj_t *timeArea = nullptr;
lv_obj_t *locationArea = nullptr;
lv_obj_t *passwordArea = nullptr;
lv_obj_t *reminderTitleArea = nullptr;
lv_obj_t *reminderTimeArea = nullptr;
lv_obj_t *reminderRepeatDropdown = nullptr;
lv_obj_t *reminderWeekdayDropdown = nullptr;
lv_obj_t *reminderMonthdayArea = nullptr;
lv_obj_t *keyboard = nullptr;
lv_obj_t *locationSuggestionButtons[maxWeatherLocationSuggestions] = {};
WeatherLocationSuggestion
    locationSuggestions[maxWeatherLocationSuggestions];
uint8_t locationSuggestionCount = 0;
uint32_t locationSuggestionDueMs = 0;
bool locationSuggestionPending = false;
String locationSuggestionQuery;
String reminderPanelSignature;

void flushDisplay(lv_display_t *display, const lv_area_t *area,
                  uint8_t *pixels) {
  const uint32_t width = area->x2 - area->x1 + 1;
  const uint32_t height = area->y2 - area->y1 + 1;
  tft.startWrite();
  tft.setAddrWindow(area->x1, area->y1, width, height);
  tft.pushColors(reinterpret_cast<uint16_t *>(pixels), width * height, true);
  tft.endWrite();
  lv_display_flush_ready(display);
}

void readTouch(lv_indev_t *, lv_indev_data_t *data) {
  uint16_t x;
  uint16_t y;
  if (!tft.getTouch(&x, &y, touchPressureThreshold)) {
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }

  data->state = LV_INDEV_STATE_PRESSED;
  data->point.x = x;
  data->point.y = y;
  Serial.printf("[TOUCH] mapped=(%d,%d)\n", data->point.x, data->point.y);
}

void setBacklight(float brightness) {
  const float boundedBrightness = brightness < 0.0f
                                      ? 0.0f
                                      : (brightness > 1.0f ? 1.0f : brightness);
  ledcWrite(backlightChannel,
            static_cast<uint32_t>(boundedBrightness * 255.0f));
}

String appointmentKey(char kind, uint8_t index) {
  return String(kind) + String(index);
}

String reminderKey(char field, uint8_t index) {
  return String("r") + field + String(index);
}

void loadAppointments() {
  for (uint8_t i = 0; i < maxAppointments; ++i) {
    appointments[i].date = preferences.getString(appointmentKey('d', i).c_str(), "");
    appointments[i].time = preferences.getString(appointmentKey('t', i).c_str(), "");
    appointments[i].title = preferences.getString(appointmentKey('n', i).c_str(), "");
  }
}

void loadReminders() {
  for (uint8_t i = 0; i < maxReminders; ++i) {
    const uint8_t repeat = preferences.getUChar(reminderKey('f', i).c_str(), 0);
    reminders[i].title = preferences.getString(reminderKey('n', i).c_str(), "");
    reminders[i].repeat = repeat <= static_cast<uint8_t>(ReminderRepeat::Monthly)
                              ? static_cast<ReminderRepeat>(repeat)
                              : ReminderRepeat::Daily;
    reminders[i].repeatDay = preferences.getUChar(reminderKey('d', i).c_str(), 0);
    reminders[i].dismissedDate =
        preferences.getString(reminderKey('x', i).c_str(), "");
  }
}

bool validDate(const String &value) {
  if (value.length() != 10 || value[4] != '-' || value[7] != '-') {
    return false;
  }

  for (uint8_t i = 0; i < value.length(); ++i) {
    if (i != 4 && i != 7 && !isDigit(value[i])) {
      return false;
    }
  }

  const int year = value.substring(0, 4).toInt();
  const int month = value.substring(5, 7).toInt();
  const int day = value.substring(8, 10).toInt();
  if (year < 2020 || month < 1 || month > 12 || day < 1) {
    return false;
  }

  const bool leapYear = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  const uint8_t daysInMonth[] = {31, static_cast<uint8_t>(leapYear ? 29 : 28),
                                 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  return day <= daysInMonth[month - 1];
}

bool validTime(const String &value) {
  if (value.length() != 5 || value[2] != ':' ||
      !isDigit(value[0]) || !isDigit(value[1]) ||
      !isDigit(value[3]) || !isDigit(value[4])) {
    return false;
  }

  const int hour = value.substring(0, 2).toInt();
  const int minute = value.substring(3, 5).toInt();
  return hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59;
}

String currentLocalDate() {
  const time_t now = time(nullptr);
  if (now < 1700000000) {
    return "";
  }

  const time_t localNow = now + weatherUtcOffsetSeconds;
  struct tm localTime;
  gmtime_r(&localNow, &localTime);
  char value[11];
  strftime(value, sizeof(value), "%Y-%m-%d", &localTime);
  return String(value);
}

bool currentLocalCalendarFields(int &weekday, int &dayOfMonth, int &daysInMonth) {
  const time_t now = time(nullptr);
  if (now < 1700000000) {
    return false;
  }

  const time_t localNow = now + weatherUtcOffsetSeconds;
  struct tm localTime;
  if (gmtime_r(&localNow, &localTime) == nullptr) {
    return false;
  }

  weekday = localTime.tm_wday;
  dayOfMonth = localTime.tm_mday;
  const int year = localTime.tm_year + 1900;
  const int month = localTime.tm_mon + 1;
  const bool leapYear = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  static const uint8_t monthLengths[] =
      {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  daysInMonth = monthLengths[month - 1] + (month == 2 && leapYear ? 1 : 0);
  return true;
}

String currentLocalTime() {
  const time_t now = time(nullptr);
  if (now < 1700000000) {
    return "--:--";
  }

  const time_t localNow = now + weatherUtcOffsetSeconds;
  struct tm localTime;
  gmtime_r(&localNow, &localTime);
  char value[6];
  strftime(value, sizeof(value), "%H:%M", &localTime);
  return String(value);
}

String currentLocalDateLabel() {
  const time_t now = time(nullptr);
  if (now < 1700000000) {
    return "Uhrzeit wartet auf WLAN";
  }

  const time_t localNow = now + weatherUtcOffsetSeconds;
  struct tm localTime;
  gmtime_r(&localNow, &localTime);
  static const char *weekdays[] = {
      "Sonntag", "Montag", "Dienstag", "Mittwoch",
      "Donnerstag", "Freitag", "Samstag"};
  char value[16];
  strftime(value, sizeof(value), "%d.%m.%Y", &localTime);
  return String(weekdays[localTime.tm_wday]) + ", " + value;
}

String todayAgenda() {
  const String today = currentLocalDate();
  if (today.isEmpty()) {
    return "Verbinde WLAN fuer Datum und Termine.";
  }

  String result;
  for (const Appointment &appointment : appointments) {
    if (appointment.date == today && !appointment.title.isEmpty()) {
      if (!result.isEmpty()) {
        result += '\n';
      }
      result += appointment.time + "  " + appointment.title;
    }
  }

  return result.isEmpty() ? "Heute keine Termine" : result;
}

bool reminderIsDue(const Reminder &reminder, const String &today,
                   const String &nowTime, int weekday, int dayOfMonth,
                   int daysInMonth) {
  if (reminder.title.isEmpty() || today.isEmpty() ||
      nowTime < reminderStartTime ||
      reminder.dismissedDate == today) {
    return false;
  }

  switch (reminder.repeat) {
    case ReminderRepeat::Daily:
      return true;
    case ReminderRepeat::Weekly:
      return reminder.repeatDay == weekday;
    case ReminderRepeat::Monthly:
      return reminder.repeatDay == dayOfMonth ||
             (reminder.repeatDay > daysInMonth && dayOfMonth == daysInMonth);
  }
  return false;
}

String reminderRepeatLabel(const Reminder &reminder) {
  static const char *weekdays[] = {"So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"};
  switch (reminder.repeat) {
    case ReminderRepeat::Daily:
      return "taeglich";
    case ReminderRepeat::Weekly:
      return String("woechentlich ") +
             weekdays[reminder.repeatDay < 7 ? reminder.repeatDay : 0];
    case ReminderRepeat::Monthly:
      return "monatlich " + String(reminder.repeatDay) + ".";
  }
  return "taeglich";
}

const char *weatherDescription(int code) {
  if (code == 0) return "Klar";
  if (code == 1) return "Ueberwiegend klar";
  if (code == 2) return "Teilweise bewoelkt";
  if (code == 3) return "Bedeckt";
  if (code == 45 || code == 48) return "Nebel";
  if (code >= 51 && code <= 57) return "Nieselregen";
  if (code >= 61 && code <= 67) return "Regen";
  if (code >= 71 && code <= 77) return "Schnee";
  if (code >= 80 && code <= 82) return "Regenschauer";
  if (code >= 95) return "Gewitter";
  return "Wetter unbekannt";
}

String urlEncode(const String &value) {
  static const char hex[] = "0123456789ABCDEF";
  String encoded;
  for (size_t i = 0; i < value.length(); ++i) {
    const uint8_t character = static_cast<uint8_t>(value[i]);
    if (isalnum(character) || character == '-' || character == '_' ||
        character == '.' || character == '~') {
      encoded += static_cast<char>(character);
    } else if (character == ' ') {
      encoded += "%20";
    } else {
      encoded += '%';
      encoded += hex[character >> 4];
      encoded += hex[character & 0x0F];
    }
  }
  return encoded;
}

void dnsResolutionCallback(const char *name, const ip_addr_t *address,
                           void *) {
  portENTER_CRITICAL(&dnsCallbackMux);
  if (dnsCallbackActive && name != nullptr &&
      strcmp(name, dnsCallbackHost) == 0) {
    dnsCallbackSucceeded =
        address != nullptr && IP_IS_V4(address) &&
        address->u_addr.ip4.addr != 0;
    if (dnsCallbackSucceeded) {
      dnsCallbackAddress = address->u_addr.ip4.addr;
    }
    dnsCallbackComplete = true;
  }
  portEXIT_CRITICAL(&dnsCallbackMux);
}

bool resolveHostWithTimeout(const String &host, IPAddress &serverIp,
                            String &error) {
  if (serverIp.fromString(host.c_str())) {
    return true;
  }
  if (host.length() >= sizeof(dnsCallbackHost)) {
    error = "DNS-Hostname ist zu lang.";
    return false;
  }

  portENTER_CRITICAL(&dnsCallbackMux);
  strlcpy(dnsCallbackHost, host.c_str(), sizeof(dnsCallbackHost));
  dnsCallbackActive = true;
  dnsCallbackComplete = false;
  dnsCallbackSucceeded = false;
  dnsCallbackAddress = 0;
  portEXIT_CRITICAL(&dnsCallbackMux);

  ip_addr_t resolvedAddress = {};
  const err_t dnsResult =
      dns_gethostbyname(host.c_str(), &resolvedAddress,
                        dnsResolutionCallback, nullptr);
  if (dnsResult == ERR_OK) {
    portENTER_CRITICAL(&dnsCallbackMux);
    dnsCallbackActive = false;
    portEXIT_CRITICAL(&dnsCallbackMux);
    if (IP_IS_V4(&resolvedAddress) &&
        resolvedAddress.u_addr.ip4.addr != 0) {
      serverIp = resolvedAddress.u_addr.ip4.addr;
      return true;
    }
    error = "DNS lieferte keine IPv4-Adresse.";
    return false;
  }
  if (dnsResult != ERR_INPROGRESS) {
    portENTER_CRITICAL(&dnsCallbackMux);
    dnsCallbackActive = false;
    portEXIT_CRITICAL(&dnsCallbackMux);
    error = "DNS-Aufloesung konnte nicht gestartet werden.";
    return false;
  }

  const uint32_t resolveStart = millis();
  while ((uint32_t)(millis() - resolveStart) < 3000) {
    bool complete;
    bool succeeded;
    uint32_t resolvedIp;
    portENTER_CRITICAL(&dnsCallbackMux);
    complete = dnsCallbackComplete;
    succeeded = dnsCallbackSucceeded;
    resolvedIp = dnsCallbackAddress;
    if (complete) {
      dnsCallbackActive = false;
    }
    portEXIT_CRITICAL(&dnsCallbackMux);

    if (complete) {
      if (succeeded) {
        serverIp = resolvedIp;
        return true;
      }
      error = "DNS-Hostname konnte nicht aufgeloest werden.";
      return false;
    }
    delay(1);
  }

  portENTER_CRITICAL(&dnsCallbackMux);
  dnsCallbackActive = false;
  portEXIT_CRITICAL(&dnsCallbackMux);
  error = "DNS-Aufloesung nach 3000 ms abgebrochen.";
  return false;
}

bool hasUsableWifiForHttp(String &error) {
  if (WiFi.status() != WL_CONNECTED) {
    error = "WLAN nicht verbunden.";
    return false;
  }

  const int32_t rssi = WiFi.RSSI();
  if (rssi <= -80) {
    error = "WLAN-Signal zu schwach (RSSI " + String(rssi) +
            " dBm; erforderlich > -80 dBm).";
    return false;
  }
  return true;
}

bool httpGet(const String &url, String &body, String &error) {
  WiFiClient client;
  HTTPClient http;
  client.setTimeout(4000);
  http.setConnectTimeout(4000);
  http.setTimeout(4000);
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  const char *responseHeaders[] = {"Transfer-Encoding"};
  http.collectHeaders(responseHeaders, 1);
  if (!hasUsableWifiForHttp(error)) {
    http.end();
    return false;
  }

  if (!url.startsWith("http://")) {
    error = "Nur HTTP-URLs werden unterstuetzt.";
    http.end();
    return false;
  }

  const uint16_t port = 80;
  const int authorityStart = 7;
  const int pathStart = url.indexOf('/', authorityStart);
  const int queryStart = url.indexOf('?', authorityStart);
  int authorityEnd = url.length();
  if (pathStart >= 0) {
    authorityEnd = pathStart;
  } else if (queryStart >= 0) {
    authorityEnd = queryStart;
  }
  const String host = url.substring(authorityStart, authorityEnd);
  const String path = pathStart >= 0
                          ? url.substring(pathStart)
                          : (queryStart >= 0
                                 ? "/" + url.substring(queryStart)
                                 : String("/"));
  if (host.isEmpty()) {
    error = "HTTP-URL enthaelt keinen Hostnamen.";
    http.end();
    return false;
  }

  IPAddress serverIp;
  if (!resolveHostWithTimeout(host, serverIp, error)) {
    http.end();
    return false;
  }
  if (!hasUsableWifiForHttp(error)) {
    http.end();
    return false;
  }
  if (!http.begin(client, host, port, path)) {
    error = "HTTP-Verbindung konnte nicht gestartet werden.";
    http.end();
    return false;
  }
  if (!hasUsableWifiForHttp(error)) {
    http.end();
    return false;
  }
  if (!client.connect(serverIp, port, 4000)) {
    error = "TCP-Verbindung zur aufgeloesten IP fehlgeschlagen.";
    http.end();
    return false;
  }

  const int responseCode = http.GET();
  if (WiFi.status() != WL_CONNECTED) {
    error = "WLAN-Verbindung getrennt.";
    http.end();
    return false;
  }
  if (responseCode != HTTP_CODE_OK) {
    error = "HTTP Fehler: " + String(responseCode);
    http.end();
    return false;
  }

  WiFiClient *stream = http.getStreamPtr();
  if (stream == nullptr) {
    error = "HTTP-Antwortstream ist nicht verfuegbar.";
    http.end();
    return false;
  }

  body = "";
  const int contentLength = http.getSize();
  String transferEncoding = http.header("Transfer-Encoding");
  transferEncoding.toLowerCase();
  const bool chunked = transferEncoding.indexOf("chunked") >= 0;
  bool bodyComplete = contentLength == 0;
  bool readFailed = false;
  String chunkSizeLine;
  uint32_t chunkBytesRemaining = 0;
  uint8_t chunkTerminatorPosition = 0;
  enum class ChunkReadState : uint8_t { Size, Data, DataTerminator };
  ChunkReadState chunkState = ChunkReadState::Size;

  const uint32_t readStart = millis();
  while ((http.connected() || stream->available() > 0) &&
         !bodyComplete && !readFailed &&
         (uint32_t)(millis() - readStart) < 3000) {
    if (stream->available() <= 0) {
      delay(1);
      continue;
    }

    const int value = stream->read();
    if (value < 0) {
      delay(1);
      continue;
    }

    const char character = static_cast<char>(value);
    if (!chunked) {
      body += character;
      bodyComplete =
          contentLength >= 0 &&
          body.length() >= static_cast<size_t>(contentLength);
      continue;
    }

    switch (chunkState) {
      case ChunkReadState::Size:
        if (character == '\n') {
          const int extensionPosition = chunkSizeLine.indexOf(';');
          if (extensionPosition >= 0) {
            chunkSizeLine.remove(extensionPosition);
          }
          chunkSizeLine.trim();
          if (chunkSizeLine.isEmpty()) {
            readFailed = true;
            break;
          }

          char *end = nullptr;
          const unsigned long chunkSize =
              strtoul(chunkSizeLine.c_str(), &end, 16);
          if (end == chunkSizeLine.c_str() || *end != '\0' ||
              chunkSize > UINT32_MAX) {
            readFailed = true;
            break;
          }
          chunkSizeLine = "";
          if (chunkSize == 0) {
            bodyComplete = true;
          } else {
            chunkBytesRemaining = static_cast<uint32_t>(chunkSize);
            chunkState = ChunkReadState::Data;
          }
        } else if (character != '\r') {
          if (chunkSizeLine.length() >= 16) {
            readFailed = true;
          } else {
            chunkSizeLine += character;
          }
        }
        break;

      case ChunkReadState::Data:
        body += character;
        if (--chunkBytesRemaining == 0) {
          chunkState = ChunkReadState::DataTerminator;
          chunkTerminatorPosition = 0;
        }
        break;

      case ChunkReadState::DataTerminator:
        if ((chunkTerminatorPosition == 0 && character != '\r') ||
            (chunkTerminatorPosition == 1 && character != '\n')) {
          readFailed = true;
        } else if (++chunkTerminatorPosition == 2) {
          chunkState = ChunkReadState::Size;
        }
        break;
    }
  }

  if (!chunked && contentLength < 0 && !http.connected() &&
      stream->available() == 0) {
    bodyComplete = true;
  }
  if ((uint32_t)(millis() - readStart) >= 3000) {
    body = "";
    error = "HTTP-Lesezeitlimit von 3000 ms ueberschritten.";
    http.end();
    return false;
  }
  if (readFailed) {
    body = "";
    error = "Ungueltige HTTP-Chunk-Antwort.";
    http.end();
    return false;
  }
  if (!bodyComplete) {
    body = "";
    error = "HTTP-Verbindung vor vollstaendigem Body beendet.";
    http.end();
    return false;
  }

  if (WiFi.status() != WL_CONNECTED) {
    body = "";
    error = "WLAN-Verbindung getrennt.";
    http.end();
    return false;
  }
  http.end();
  return true;
}

bool updateWeather() {
  const bool updated = [&]() {
    String networkError;
    if (!hasUsableWifiForHttp(networkError)) {
      lastError = networkError;
      weatherSummary = lastError;
      return false;
    }

    if (!hasWeatherLocation) {
      lastError = "Bitte zuerst einen Wetterort einstellen.";
      weatherSummary = lastError;
      return false;
    }

    String url = "http://api.open-meteo.com/v1/forecast?latitude=";
    url += String(weatherLatitude, 5);
    url += "&longitude=" + String(weatherLongitude, 5);
    url += "&current=temperature_2m,weather_code&timezone=auto";

    String body;
    String error;
    if (!httpGet(url, body, error)) {
      lastError = error;
      weatherSummary = error;
      return false;
    }

    JsonDocument document;
    const DeserializationError parseError = deserializeJson(document, body);
    if (parseError) {
      lastError = "Wetterdaten ungueltig: " + String(parseError.c_str());
      weatherSummary = lastError;
      return false;
    }

    JsonObject current = document["current"];
    if (current.isNull() || current["temperature_2m"].isNull() ||
        current["weather_code"].isNull()) {
      lastError = "Wetterdienst lieferte keine aktuellen Werte.";
      weatherSummary = lastError;
      return false;
    }

    currentTemperature = current["temperature_2m"].as<float>();
    currentWeatherCode = current["weather_code"].as<int>();
    weatherUtcOffsetSeconds = document["utc_offset_seconds"] | 3600;
    preferences.putInt("utcOffset", weatherUtcOffsetSeconds);
    weatherSummary = String(currentTemperature, 1) + " C, " +
                     weatherDescription(currentWeatherCode);
    preferences.putFloat("temperature", currentTemperature);
    preferences.putInt("weatherCode", currentWeatherCode);
    lastError = "";
    return true;
  }();

  lastWeatherFetchMs = millis();
  weatherFetchFailed = !updated;
  if (!updated && WiFi.status() == WL_CONNECTED) {
    weatherBlockedOnCurrentWifi = true;
    Serial.println(
        "[NET] Wetter-Sync fuer dieses WLAN pausiert (kein Internet/Captive-Portal).");
  }
  tft.setTouch(touchCalibration);
  return updated;
}

bool fetchWeatherLocationSuggestions(
    const String &query, uint8_t requestedCount,
    WeatherLocationSuggestion *suggestions, uint8_t &suggestionCount,
    String &error) {
  const String url =
      "http://geocoding-api.open-meteo.com/v1/search?name=" +
      urlEncode(query) + "&count=" + String(requestedCount) +
      "&language=de&format=json";
  String payload;
  if (!httpGet(url, payload, error)) {
    return false;
  }

  JsonDocument filter;
  filter["results"][0]["name"] = true;
  filter["results"][0]["admin1"] = true;
  filter["results"][0]["country"] = true;
  filter["results"][0]["latitude"] = true;
  filter["results"][0]["longitude"] = true;

  JsonDocument document;
  const DeserializationError err = deserializeJson(
      document, payload, DeserializationOption::Filter(filter));
  if (err) {
    error = "JSON Fehler";
    return false;
  }

  JsonArray results = document["results"].as<JsonArray>();
  suggestionCount = 0;
  if (results.isNull()) {
    return true;
  }

  for (JsonObject location : results) {
    if (suggestionCount >= requestedCount ||
        location["latitude"].isNull() || location["longitude"].isNull()) {
      continue;
    }

    WeatherLocationSuggestion &suggestion = suggestions[suggestionCount++];
    suggestion.name = location["name"] | "";
    suggestion.admin1 = location["admin1"] | "";
    suggestion.country = location["country"] | "";
    suggestion.latitude = location["latitude"].as<float>();
    suggestion.longitude = location["longitude"].as<float>();
  }
  return true;
}

void saveWeatherLocation(
    const String &query, const WeatherLocationSuggestion &suggestion) {
  weatherLatitude = suggestion.latitude;
  weatherLongitude = suggestion.longitude;
  weatherLocationQuery = query;
  weatherLocation = suggestion.name.isEmpty() ? query : suggestion.name;
  const String locality = !suggestion.admin1.isEmpty()
                              ? suggestion.admin1
                              : suggestion.country;
  if (!locality.isEmpty() && weatherLocation != locality) {
    weatherLocation += ", " + locality;
  }

  hasWeatherLocation = true;
  preferences.putString("location", weatherLocation);
  preferences.putString("locationQuery", weatherLocationQuery);
  preferences.putFloat("latitude", weatherLatitude);
  preferences.putFloat("longitude", weatherLongitude);
  preferences.putBool("hasLocation", true);
  weatherBlockedOnCurrentWifi = false;
  updateWeather();
}

bool resolveWeatherLocation(const String &place) {
  if (WiFi.status() != WL_CONNECTED) {
    lastError = "WLAN nicht verbunden";
    Serial.println(lastError.c_str());
    return false;
  }

  String query = place;
  query.trim();
  if (query.isEmpty()) {
    lastError = "Bitte einen Ort eingeben.";
    return false;
  }

  WeatherLocationSuggestion suggestions[maxWeatherLocationSuggestions];
  uint8_t suggestionCount = 0;
  String error;
  if (!fetchWeatherLocationSuggestions(query, 1, suggestions,
                                       suggestionCount, error)) {
    lastError = error;
    Serial.println(lastError.c_str());
    return false;
  }
  if (suggestionCount == 0) {
    lastError = "Kein passender Ort gefunden.";
    Serial.println(lastError.c_str());
    return false;
  }

  saveWeatherLocation(query, suggestions[0]);
  return true;
}

lv_obj_t *makeLabel(lv_obj_t *parent, const String &text, int x, int y,
                    int width, int height, uint32_t color);
lv_obj_t *makeButton(lv_obj_t *parent, const String &text, int x, int y,
                     int width, int height, lv_event_cb_t callback,
                     void *userData = nullptr,
                     uint32_t backgroundColor = 0x2563EB,
                     uint32_t textColor = 0xFFFFFF,
                     lv_opa_t backgroundOpacity = LV_OPA_COVER);
void dismissDashboardReminder(lv_event_t *event);
void activityCallback(lv_event_t *event);

void refreshDashboard() {
  if (clockLabel != nullptr && lv_obj_is_valid(clockLabel)) {
    const String clockTime = currentLocalTime();
    if (clockTime != lastDisplayedClockTime) {
      lv_label_set_text(clockLabel, clockTime.c_str());
      lastDisplayedClockTime = clockTime;
    }
  }
  if (dateLabel != nullptr && lv_obj_is_valid(dateLabel)) {
    lv_label_set_text(dateLabel, currentLocalDateLabel().c_str());
  }
  if (weatherLabel != nullptr && lv_obj_is_valid(weatherLabel)) {
    String text = weatherLocation.isEmpty() ? "Wetterort nicht eingestellt"
                                            : weatherLocation + "\n" + weatherSummary;
    lv_label_set_text(weatherLabel, text.c_str());
  }
  if (weatherLocationLabel != nullptr &&
      lv_obj_is_valid(weatherLocationLabel)) {
    const String location = weatherLocation.isEmpty()
                                ? "Wetterort nicht eingestellt"
                                : weatherLocation;
    lv_label_set_text(weatherLocationLabel, location.c_str());
  }
  if (weatherTempLabel != nullptr && lv_obj_is_valid(weatherTempLabel)) {
    lv_label_set_text(weatherTempLabel, weatherSummary.c_str());
  }
  if (agendaLabel != nullptr && lv_obj_is_valid(agendaLabel)) {
    const String agenda = todayAgenda();
    lv_label_set_text(agendaLabel, agenda.c_str());
  }
  if (reminderPanel != nullptr && lv_obj_is_valid(reminderPanel)) {
    const String today = currentLocalDate();
    const String nowTime = currentLocalTime();
    int weekday = -1;
    int dayOfMonth = 0;
    int daysInMonth = 0;
    String signature = today + "|" + nowTime;
    if (currentLocalCalendarFields(weekday, dayOfMonth, daysInMonth)) {
      for (uint8_t i = 0; i < maxReminders; ++i) {
        if (reminderIsDue(reminders[i], today, nowTime, weekday, dayOfMonth,
                          daysInMonth)) {
          signature += "|" + String(i);
        }
      }
    }

    if (signature != reminderPanelSignature) {
      reminderPanelSignature = signature;
      lv_obj_clean(reminderPanel);
      uint8_t displayed = 0;
      uint8_t dueCount = 0;
      if (currentLocalCalendarFields(weekday, dayOfMonth, daysInMonth)) {
        for (uint8_t i = 0; i < maxReminders; ++i) {
          if (!reminderIsDue(reminders[i], today, nowTime, weekday, dayOfMonth,
                             daysInMonth)) {
            continue;
          }
          ++dueCount;
          if (displayed >= maxDashboardReminders) {
            continue;
          }

          lv_obj_t *row = lv_obj_create(reminderPanel);
          lv_obj_set_pos(row, 0, displayed * 34);
          lv_obj_set_size(row, 215, 32);
          lv_obj_set_style_pad_all(row, 1, LV_PART_MAIN);
          makeLabel(row, reminders[i].title, 2, 1, 174, 28,
                    dashboardTextColor);
          makeButton(row, "X", 180, 0, 32, 30, dismissDashboardReminder,
                     reinterpret_cast<void *>(static_cast<uintptr_t>(i)),
                     0xFFFFFF, dashboardTextColor, LV_OPA_70);
          ++displayed;
        }
      }
      if (dueCount == 0) {
        makeLabel(reminderPanel, "Keine faelligen Erinnerungen", 4, 4, 215, 30,
                  dashboardTextColor);
      } else if (dueCount > maxDashboardReminders) {
        makeLabel(reminderPanel,
                  String("+ ") + String(dueCount - maxDashboardReminders) +
                      " weitere",
                  4, 66, 215, 20, dashboardTextColor);
      }
    }
  }
}

void activityCallback(lv_event_t *event) {
  if (lv_event_get_code(event) == LV_EVENT_PRESSED) {
    Serial.println("[UI] LVGL pressed");
  }
}

void keyboardValueChanged(lv_event_t *) {
  Serial.println("[UI] keyboard input");
}

void keyboardCloseCallback(lv_event_t *event) {
  const lv_event_code_t code = lv_event_get_code(event);
  if (code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
    lv_obj_add_flag(static_cast<lv_obj_t *>(lv_event_get_target(event)),
                    LV_OBJ_FLAG_HIDDEN);
    Serial.println("[UI] keyboard closed");
  }
}

void createKeyboard(lv_obj_t *textarea) {
  keyboard = lv_keyboard_create(currentScreen);
  lv_obj_set_size(keyboard, displayWidth, keyboardHeight);
  lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_text_opa(keyboard, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_add_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
  lv_keyboard_set_textarea(keyboard, textarea);
  lv_obj_add_event_cb(keyboard, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(keyboard, keyboardValueChanged, LV_EVENT_VALUE_CHANGED,
                      nullptr);
  lv_obj_add_event_cb(keyboard, keyboardCloseCallback, LV_EVENT_READY, nullptr);
  lv_obj_add_event_cb(keyboard, keyboardCloseCallback, LV_EVENT_CANCEL, nullptr);
}

void preparePage(uint32_t background = 0x101827,
                 uint32_t textColor = 0xF5F7FA,
                 bool useBackgroundImage = false) {
  currentScreen = lv_scr_act();
  pageUsesBackgroundImage = useBackgroundImage;
  lv_obj_clean(currentScreen);
  lv_obj_add_event_cb(currentScreen, activityCallback, LV_EVENT_PRESSED, nullptr);
  setBacklight(0.8f);
  lv_obj_set_style_bg_color(currentScreen, lv_color_hex(background), LV_PART_MAIN);
  if (useBackgroundImage) {
    lv_obj_set_style_bg_image_src(currentScreen, &backgroundImage, LV_PART_MAIN);
    lv_obj_set_style_bg_image_opa(currentScreen, LV_OPA_COVER, LV_PART_MAIN);
  }
  lv_obj_set_style_text_color(currentScreen, lv_color_hex(textColor), LV_PART_MAIN);
  lv_obj_set_style_text_opa(currentScreen, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_text_font(currentScreen, &lv_font_montserrat_14, LV_PART_MAIN);
  clockLabel = nullptr;
  lastDisplayedClockTime = "";
  dateLabel = nullptr;
  weatherLabel = nullptr;
  weatherLocationLabel = nullptr;
  weatherTempLabel = nullptr;
  agendaLabel = nullptr;
  statusLabel = nullptr;
  calendarEventsPane = nullptr;
  reminderPanel = nullptr;
  titleArea = nullptr;
  dateArea = nullptr;
  timeArea = nullptr;
  locationArea = nullptr;
  passwordArea = nullptr;
  reminderTitleArea = nullptr;
  reminderTimeArea = nullptr;
  reminderRepeatDropdown = nullptr;
  reminderWeekdayDropdown = nullptr;
  reminderMonthdayArea = nullptr;
  keyboard = nullptr;
  for (lv_obj_t *&button : locationSuggestionButtons) {
    button = nullptr;
  }
  locationSuggestionCount = 0;
  locationSuggestionPending = false;
  locationSuggestionQuery = "";
  reminderPanelSignature = "";
}

lv_obj_t *makeLabel(lv_obj_t *parent, const String &text, int x, int y,
                    int width = 300, int height = 28, uint32_t color = 0xF5F7FA) {
  lv_obj_t *label = lv_label_create(parent);
  lv_label_set_text(label, text.c_str());
  lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
  lv_obj_set_pos(label, x, y);
  lv_obj_set_size(label, width, height);
  const lv_color_t textColor =
      pageUsesBackgroundImage || parent != currentScreen
          ? lv_color_black()
          : lv_color_hex(color);
  lv_obj_set_style_text_color(label, textColor, LV_PART_MAIN);
  lv_obj_set_style_text_opa(label, LV_OPA_COVER, LV_PART_MAIN);
  return label;
}

void styleLightSurface(lv_obj_t *surface,
                       lv_opa_t backgroundOpacity = LV_OPA_COVER) {
  lv_obj_set_style_bg_color(surface, lv_color_white(), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(surface, backgroundOpacity, LV_PART_MAIN);
  lv_obj_set_style_text_color(surface, lv_color_black(), LV_PART_MAIN);
  lv_obj_set_style_text_opa(surface, LV_OPA_COVER, LV_PART_MAIN);
}

void styleTextInput(lv_obj_t *input) {
  lv_obj_set_style_text_color(input, lv_color_black(), LV_PART_MAIN);
  lv_obj_set_style_text_opa(input, LV_OPA_COVER, LV_PART_MAIN);
}

lv_obj_t *makeContrastPanel(lv_obj_t *parent, int x, int y, int width, int height) {
  lv_obj_t *panel = lv_obj_create(parent);
  lv_obj_set_pos(panel, x, y);
  lv_obj_set_size(panel, width, height);
  lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(panel, lv_color_white(), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(panel, static_cast<lv_opa_t>(200), LV_PART_MAIN);
  lv_obj_set_style_border_width(panel, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(panel, 10, LV_PART_MAIN);
  lv_obj_add_event_cb(panel, activityCallback, LV_EVENT_PRESSED, nullptr);
  return panel;
}

lv_obj_t *makeButton(lv_obj_t *parent, const String &text, int x, int y,
                     int width, int height, lv_event_cb_t callback,
                     void *userData, uint32_t backgroundColor,
                     uint32_t textColor, lv_opa_t backgroundOpacity) {
  lv_obj_t *button = lv_button_create(parent);
  lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_pos(button, x, y);
  lv_obj_set_size(button, width, height);
  lv_obj_set_style_bg_color(button, lv_color_hex(backgroundColor), LV_PART_MAIN);
  const bool lightButton = backgroundColor == 0xFFFFFF;
  lv_obj_set_style_bg_opa(button, lightButton ? LV_OPA_COVER : backgroundOpacity,
                          LV_PART_MAIN);
  lv_obj_add_event_cb(button, activityCallback, LV_EVENT_PRESSED, nullptr);
  if (callback != nullptr) {
    lv_obj_add_event_cb(button, [](lv_event_t *event) {
      const lv_obj_t *label = lv_obj_get_child(
          static_cast<lv_obj_t *>(lv_event_get_target(event)), 0);
      if (label != nullptr) {
        Serial.print("[UI] ");
        Serial.println(lv_label_get_text(label));
      } else {
        Serial.println("[UI] button clicked");
      }
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, userData);
  }

  lv_obj_t *label = lv_label_create(button);
  lv_label_set_text(label, text.c_str());
  lv_obj_set_style_text_color(
      label, lightButton ? lv_color_black() : lv_color_hex(textColor),
      LV_PART_MAIN);
  lv_obj_set_style_text_opa(label, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_center(label);
  return button;
}

void showDashboard();
void showSettings();
void showCalendar();
void showReminders();
void renderRemindersPage();
void showWifiNetworks();
void showWeatherLocationForm();
void locationSuggestionSelected(lv_event_t *event);
void locationInputChanged(lv_event_t *event);
void focusKeyboardCallback(lv_event_t *event);
void dismissDashboardReminder(lv_event_t *event);

void backToDashboard(lv_event_t *) {
  showDashboard();
}

void settingsButtonCallback(lv_event_t *) {
  showSettings();
}

void calendarButtonCallback(lv_event_t *) {
  showCalendar();
}

bool dashboardActionCooldownElapsed() {
  const uint32_t now = millis();
  if (now - lastDashboardActionMs < dashboardTouchCooldownMs) {
    return false;
  }
  lastDashboardActionMs = now;
  return true;
}

void dashboardSettingsButtonCallback(lv_event_t *) {
  if (dashboardActionCooldownElapsed()) {
    showSettings();
  }
}

void dashboardCalendarButtonCallback(lv_event_t *) {
  if (dashboardActionCooldownElapsed()) {
    showCalendar();
  }
}

void dashboardRemindersButtonCallback(lv_event_t *) {
  if (dashboardActionCooldownElapsed()) {
    showReminders();
  }
}

void showDashboard() {
  preparePage(0x101827, dashboardTextColor, true);

  clockLabel = makeLabel(currentScreen, "--:--", 14, 28, 198, 70,
                         dashboardTextColor);
  lv_obj_clear_flag(clockLabel, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_text_font(clockLabel, &lv_font_montserrat_48, LV_PART_MAIN);
  lv_obj_set_style_transform_pivot_x(clockLabel, 0, LV_PART_MAIN);
  lv_obj_set_style_transform_pivot_y(clockLabel, 0, LV_PART_MAIN);
  lv_obj_set_style_transform_scale(clockLabel, 350, LV_PART_MAIN);
  lv_obj_set_style_text_letter_space(clockLabel, 3, LV_PART_MAIN);
  dateLabel = makeLabel(currentScreen, "Datum wird geladen", 215, 8, 255, 68,
                        dashboardTextColor);
  lv_obj_set_style_text_font(dateLabel, &lv_font_montserrat_28, LV_PART_MAIN);
  lv_obj_set_style_text_align(dateLabel, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
  lv_obj_align(dateLabel, LV_ALIGN_TOP_RIGHT, -8, 8);

  weatherLocationLabel =
      makeLabel(currentScreen, "", 24, 172, 178, 22, 0x000000);
  lv_obj_clear_flag(weatherLocationLabel, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_text_font(weatherLocationLabel, &lv_font_montserrat_18,
                             LV_PART_MAIN);
  lv_label_set_long_mode(weatherLocationLabel, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_color(weatherLocationLabel, lv_color_black(),
                              LV_PART_MAIN);
  lv_obj_set_style_text_opa(weatherLocationLabel, LV_OPA_COVER, LV_PART_MAIN);
  weatherTempLabel =
      makeLabel(currentScreen, "", 24, 196, 178, 42, 0x000000);
  lv_obj_clear_flag(weatherTempLabel, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_text_font(weatherTempLabel, &lv_font_montserrat_20,
                             LV_PART_MAIN);
  lv_obj_set_style_text_color(weatherTempLabel, lv_color_black(), LV_PART_MAIN);
  lv_obj_set_style_text_opa(weatherTempLabel, LV_OPA_COVER, LV_PART_MAIN);
  makeContrastPanel(currentScreen, 238, 80, 234, 174);
  makeLabel(currentScreen, "Erinnerungen", 245, 86, 220, 24,
            dashboardTextColor);
  reminderPanel = lv_obj_create(currentScreen);
  lv_obj_set_pos(reminderPanel, 245, 110);
  lv_obj_set_size(reminderPanel, 225, 76);
  lv_obj_set_style_pad_all(reminderPanel, 2, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(reminderPanel, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(reminderPanel, 0, LV_PART_MAIN);
  makeLabel(currentScreen, "Heutige Termine", 245, 190, 220, 22,
            dashboardTextColor);
  agendaLabel = makeLabel(currentScreen, "", 245, 214, 220, 40,
                          dashboardTextColor);
  refreshDashboard();

  lv_obj_t *settingsButton = makeButton(
      currentScreen, "Einstellungen", 10, 258, 145, 50,
      dashboardSettingsButtonCallback, nullptr, 0xFFFFFF, dashboardTextColor,
      LV_OPA_70);
  lv_obj_t *calendarButton = makeButton(
      currentScreen, "Kalender", 165, 258, 145, 50,
      dashboardCalendarButtonCallback, nullptr, 0xFFFFFF, dashboardTextColor,
      LV_OPA_70);
  lv_obj_t *remindersButton = makeButton(
      currentScreen, "Erinnerungen", 320, 258, 150, 50,
      dashboardRemindersButtonCallback, nullptr, 0xFFFFFF,
      dashboardTextColor, LV_OPA_70);
  lv_obj_move_foreground(settingsButton);
  lv_obj_move_foreground(calendarButton);
  lv_obj_move_foreground(remindersButton);
}

void connectToWifi(const String &ssid, const String &password) {
  selectedSsid = ssid;
  preferences.putString("wifiSsid", ssid);
  preferences.putString("wifiPassword", password);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.begin(ssid.c_str(), password.c_str());
  connectingToWifi = true;
  wifiConnectStartedMs = millis();

  preparePage();
  makeLabel(currentScreen, "Verbinde mit WLAN:", 10, 25);
  makeLabel(currentScreen, ssid, 10, 55, 300, 48, 0x93C5FD);
  statusLabel = makeLabel(currentScreen, "Verbindung wird hergestellt ...",
                          10, 115, 300, 55);
  makeButton(currentScreen, "Zurueck", 10, 258, 145, 48, settingsButtonCallback);
}

void showPasswordForm(lv_event_t *) {
  preparePage();
  makeLabel(currentScreen, "WLAN-Passwort", 10, 18);
  makeLabel(currentScreen, selectedSsid, 10, 48, 300, 30, 0x93C5FD);
  passwordArea = lv_textarea_create(currentScreen);
  styleTextInput(passwordArea);
  lv_textarea_set_password_mode(passwordArea, true);
  lv_textarea_set_placeholder_text(passwordArea, "Passwort");
  lv_obj_set_pos(passwordArea, 10, 82);
  lv_obj_set_size(passwordArea, 300, 40);
  lv_obj_add_event_cb(passwordArea, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(passwordArea, focusKeyboardCallback, LV_EVENT_ALL,
                      nullptr);
  createKeyboard(passwordArea);
  makeButton(currentScreen, "Verbinden", 320, 48, 145, 40, [](lv_event_t *event) {
    String password = lv_textarea_get_text(passwordArea);
    connectToWifi(selectedSsid, password);
  });
  makeButton(currentScreen, "Abbrechen", 320, 96, 145, 40, [](lv_event_t *) {
    showWifiNetworks();
  });
  lv_obj_add_event_cb(passwordArea, [](lv_event_t *event) {
    if (lv_event_get_code(event) == LV_EVENT_FOCUSED && keyboard != nullptr) {
      lv_obj_remove_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
      lv_keyboard_set_textarea(keyboard,
                               static_cast<lv_obj_t *>(lv_event_get_target(event)));
    }
  }, LV_EVENT_ALL, nullptr);
}

void wifiNetworkCallback(lv_event_t *event) {
  Serial.println("[UI] WLAN-Netzwerk gewaehlt");
  const uintptr_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  if (index >= wifiNetworkCount) {
    lastError = "WLAN-Auswahl ist nicht mehr gueltig.";
    showWifiNetworks();
    return;
  }

  selectedSsid = wifiNames[index];
  showPasswordForm(nullptr);
}

void showWifiNetworks() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  const int found = WiFi.scanNetworks(false, true);
  wifiNetworkCount = 0;
  for (int i = 0; i < found && wifiNetworkCount < maxWifiNetworks; ++i) {
    wifiNames[wifiNetworkCount] = WiFi.SSID(i);
    wifiLabels[wifiNetworkCount] = WiFi.SSID(i).isEmpty()
        ? String("(versteckte SSID)")
        : WiFi.SSID(i);
    wifiLabels[wifiNetworkCount] += "  ";
    wifiLabels[wifiNetworkCount] += String(WiFi.RSSI(i));
    wifiLabels[wifiNetworkCount] += " dBm";
    ++wifiNetworkCount;
  }
  WiFi.scanDelete();

  preparePage();
  makeLabel(currentScreen, "WLAN-Netzwerke", 10, 12, 300, 28, 0xFBBF24);
  makeButton(currentScreen, "Zurueck", 330, 8, 140, 38, settingsButtonCallback);
  lv_obj_t *list = lv_obj_create(currentScreen);
  styleLightSurface(list);
  lv_obj_set_pos(list, 10, 55);
  lv_obj_set_size(list, 460, 255);
  lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(list, 6, LV_PART_MAIN);

  if (found < 0) {
    makeLabel(list, "WLAN-Suche fehlgeschlagen: " + String(found), 8, 8);
  } else if (wifiNetworkCount == 0) {
    makeLabel(list, "Keine Netzwerke gefunden.", 8, 8);
  } else {
    for (uint8_t i = 0; i < wifiNetworkCount; ++i) {
      lv_obj_t *button = lv_button_create(list);
      lv_obj_set_style_bg_color(button, lv_color_white(), LV_PART_MAIN);
      lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN);
      lv_obj_set_style_text_color(button, lv_color_black(), LV_PART_MAIN);
      lv_obj_set_style_text_opa(button, LV_OPA_COVER, LV_PART_MAIN);
      lv_obj_set_size(button, 430, 42);
      lv_obj_add_event_cb(button, activityCallback, LV_EVENT_PRESSED, nullptr);
      lv_obj_add_event_cb(button, [](lv_event_t *event) {
        const lv_obj_t *label = lv_obj_get_child(
            static_cast<lv_obj_t *>(lv_event_get_target(event)), 0);
        if (label != nullptr) {
          Serial.print("[UI] WLAN ");
          Serial.println(lv_label_get_text(label));
        }
      }, LV_EVENT_CLICKED, nullptr);
      lv_obj_add_event_cb(button, wifiNetworkCallback, LV_EVENT_CLICKED,
                          reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
      lv_obj_t *label = lv_label_create(button);
      lv_label_set_text(label, wifiLabels[i].c_str());
      lv_obj_set_style_text_color(label, lv_color_black(), LV_PART_MAIN);
      lv_obj_set_style_text_opa(label, LV_OPA_COVER, LV_PART_MAIN);
      lv_obj_center(label);
    }
  }
}

void showSettings() {
  preparePage(0xF5F7FA, 0x000000);
  makeLabel(currentScreen, "Einstellungen", 10, 15, 300, 32, 0x000000);
  makeLabel(currentScreen, "Wetterort: " +
            (weatherLocation.isEmpty() ? String("nicht eingestellt") : weatherLocation),
            10, 55, 460, 40, 0x000000);
  makeButton(currentScreen, "WLAN suchen", 10, 105, 220, 48,
             [](lv_event_t *) { showWifiNetworks(); });
  makeButton(currentScreen, "Wetterort aendern", 10, 165, 220, 48,
             [](lv_event_t *) { showWeatherLocationForm(); });
  makeButton(currentScreen, "Kalender", 245, 105, 225, 48,
             calendarButtonCallback);
  makeButton(currentScreen, "Zurueck", 10, 225, 220, 48,
             backToDashboard);
  if (!lastError.isEmpty()) {
    statusLabel = makeLabel(currentScreen, lastError, 245, 225, 225, 60, 0x000000);
  } else if (WiFi.status() == WL_CONNECTED) {
    makeLabel(currentScreen, "WLAN verbunden: " + WiFi.SSID(), 245, 225, 225, 60, 0x000000);
  } else {
    makeLabel(currentScreen, "WLAN nicht verbunden", 245, 225, 225, 30, 0x000000);
  }
}

void showWeatherLocationForm() {
  preparePage();
  makeLabel(currentScreen, "Wetterort eingeben", 10, 18, 300, 30, 0xFBBF24);
  makeLabel(currentScreen, "Stadt oder Postleitzahl", 10, 49, 300, 25);
  locationArea = lv_textarea_create(currentScreen);
  styleTextInput(locationArea);
  lv_textarea_set_placeholder_text(locationArea, "z.B. Zuerich");
  if (!weatherLocationQuery.isEmpty()) {
    lv_textarea_set_text(locationArea, weatherLocationQuery.c_str());
  } else if (!weatherLocation.isEmpty()) {
    lv_textarea_set_text(locationArea, weatherLocation.c_str());
  }
  lv_obj_set_pos(locationArea, 10, 80);
  lv_obj_set_size(locationArea, 295, 42);
  lv_obj_add_event_cb(locationArea, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(locationArea, focusKeyboardCallback, LV_EVENT_ALL,
                      nullptr);
  lv_obj_add_event_cb(locationArea, locationInputChanged,
                      LV_EVENT_VALUE_CHANGED, nullptr);
  createKeyboard(locationArea);
  makeButton(currentScreen, "Speichern", 320, 52, 145, 40, [](lv_event_t *) {
    const String place = lv_textarea_get_text(locationArea);
    if (place.isEmpty()) {
      lastError = "Bitte einen Ort eingeben.";
      showWeatherLocationForm();
      return;
    }

    String query = place;
    query.trim();
    if (query == locationSuggestionQuery && locationSuggestionCount > 0) {
      saveWeatherLocation(query, locationSuggestions[0]);
      showDashboard();
    } else if (resolveWeatherLocation(query)) {
      showDashboard();
    } else {
      showWeatherLocationForm();
      statusLabel = makeLabel(currentScreen, lastError, 320, 105, 145, 34, 0xFCA5A5);
    }
  });
  makeButton(currentScreen, "Abbrechen", 320, 100, 145, 40, settingsButtonCallback);
}

void hideLocationSuggestionButtons() {
  for (lv_obj_t *button : locationSuggestionButtons) {
    if (button != nullptr && lv_obj_is_valid(button)) {
      lv_obj_add_flag(button, LV_OBJ_FLAG_HIDDEN);
    }
  }
}

void renderLocationSuggestionButtons() {
  for (uint8_t i = 0; i < maxWeatherLocationSuggestions; ++i) {
    if (i >= locationSuggestionCount) {
      if (locationSuggestionButtons[i] != nullptr &&
          lv_obj_is_valid(locationSuggestionButtons[i])) {
        lv_obj_add_flag(locationSuggestionButtons[i], LV_OBJ_FLAG_HIDDEN);
      }
      continue;
    }

    const WeatherLocationSuggestion &suggestion = locationSuggestions[i];
    String label = suggestion.name;
    const String qualifier = !suggestion.admin1.isEmpty()
                                 ? suggestion.admin1
                                 : suggestion.country;
    if (!qualifier.isEmpty() && qualifier != label) {
      label += ", " + qualifier;
    }

    if (locationSuggestionButtons[i] == nullptr ||
        !lv_obj_is_valid(locationSuggestionButtons[i])) {
      locationSuggestionButtons[i] = makeButton(
          currentScreen, label, 10 + i * 116, 126, 112, 30,
          locationSuggestionSelected,
          reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
      lv_obj_t *buttonLabel = lv_obj_get_child(locationSuggestionButtons[i], 0);
      lv_label_set_long_mode(buttonLabel, LV_LABEL_LONG_DOT);
      lv_obj_set_width(buttonLabel, 102);
      lv_obj_center(buttonLabel);
    } else {
      lv_obj_t *buttonLabel = lv_obj_get_child(locationSuggestionButtons[i], 0);
      lv_label_set_text(buttonLabel, label.c_str());
      lv_obj_remove_flag(locationSuggestionButtons[i], LV_OBJ_FLAG_HIDDEN);
    }
  }
}

void locationSuggestionSelected(lv_event_t *event) {
  const uintptr_t index = reinterpret_cast<uintptr_t>(
      lv_event_get_user_data(event));
  if (index >= locationSuggestionCount) {
    return;
  }

  const WeatherLocationSuggestion suggestion = locationSuggestions[index];
  saveWeatherLocation(locationSuggestionQuery, suggestion);
  showDashboard();
}

void locationInputChanged(lv_event_t *event) {
  String query = lv_textarea_get_text(
      static_cast<lv_obj_t *>(lv_event_get_target(event)));
  query.trim();
  locationSuggestionPending = query.length() >= 3;
  locationSuggestionDueMs = millis() + locationSuggestionDebounceMs;
  locationSuggestionCount = 0;
  locationSuggestionQuery = "";
  hideLocationSuggestionButtons();
}

void processLocationSuggestionDebounce() {
  if (!locationSuggestionPending ||
      static_cast<int32_t>(millis() - locationSuggestionDueMs) < 0) {
    return;
  }
  locationSuggestionPending = false;

  if (locationArea == nullptr || !lv_obj_is_valid(locationArea)) {
    return;
  }
  String query = lv_textarea_get_text(locationArea);
  query.trim();
  if (query.length() < 3) {
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WLAN nicht verbunden; Ortsvorschlaege uebersprungen.");
    return;
  }

  WeatherLocationSuggestion suggestions[maxWeatherLocationSuggestions];
  uint8_t suggestionCount = 0;
  String error;
  if (!fetchWeatherLocationSuggestions(
          query, maxWeatherLocationSuggestions, suggestions,
          suggestionCount, error)) {
    Serial.println(error.c_str());
    return;
  }

  locationSuggestionQuery = query;
  locationSuggestionCount = suggestionCount;
  for (uint8_t i = 0; i < suggestionCount; ++i) {
    locationSuggestions[i] = suggestions[i];
  }
  renderLocationSuggestionButtons();
}

void focusKeyboardCallback(lv_event_t *event) {
  if (lv_event_get_code(event) == LV_EVENT_FOCUSED && keyboard != nullptr) {
    if (calendarEventsPane != nullptr &&
        lv_obj_is_valid(calendarEventsPane)) {
      lv_obj_add_flag(calendarEventsPane, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_remove_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_keyboard_set_textarea(keyboard,
                             static_cast<lv_obj_t *>(lv_event_get_target(event)));
    lv_obj_move_foreground(keyboard);
  }
}

void reminderRepeatChanged(lv_event_t *) {
  if (reminderRepeatDropdown == nullptr) {
    return;
  }

  const uint16_t repeat = lv_dropdown_get_selected(reminderRepeatDropdown);
  if (reminderWeekdayDropdown != nullptr) {
    if (repeat == static_cast<uint16_t>(ReminderRepeat::Weekly)) {
      lv_obj_remove_flag(reminderWeekdayDropdown, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(reminderWeekdayDropdown, LV_OBJ_FLAG_HIDDEN);
    }
  }
  if (reminderMonthdayArea != nullptr) {
    if (repeat == static_cast<uint16_t>(ReminderRepeat::Monthly)) {
      lv_obj_remove_flag(reminderMonthdayArea, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(reminderMonthdayArea, LV_OBJ_FLAG_HIDDEN);
    }
  }
}

bool validMonthday(const String &value) {
  if (value.isEmpty() || value.length() > 2) {
    return false;
  }
  for (size_t i = 0; i < value.length(); ++i) {
    if (!isDigit(value[i])) {
      return false;
    }
  }
  const int day = value.toInt();
  return day >= 1 && day <= 31;
}

void addReminder(lv_event_t *) {
  const String title = lv_textarea_get_text(reminderTitleArea);
  const uint16_t repeatIndex = lv_dropdown_get_selected(reminderRepeatDropdown);
  uint8_t repeatDay = 0;
  if (repeatIndex == static_cast<uint16_t>(ReminderRepeat::Weekly)) {
    repeatDay = static_cast<uint8_t>(
        lv_dropdown_get_selected(reminderWeekdayDropdown));
  } else if (repeatIndex == static_cast<uint16_t>(ReminderRepeat::Monthly)) {
    const String day = lv_textarea_get_text(reminderMonthdayArea);
    if (!validMonthday(day)) {
      lastError = "Monatstag muss zwischen 1 und 31 liegen.";
      renderRemindersPage();
      return;
    }
    repeatDay = static_cast<uint8_t>(day.toInt());
  }

  if (title.isEmpty()) {
    lastError = "Bitte einen Erinnerungstext eingeben.";
    renderRemindersPage();
    return;
  }

  for (uint8_t i = 0; i < maxReminders; ++i) {
    if (!reminders[i].title.isEmpty()) {
      continue;
    }

    reminders[i] = {title, static_cast<ReminderRepeat>(repeatIndex), repeatDay, ""};
    preferences.putString(reminderKey('n', i).c_str(), title);
    preferences.putUChar(reminderKey('f', i).c_str(),
                         static_cast<uint8_t>(reminders[i].repeat));
    preferences.putUChar(reminderKey('d', i).c_str(), repeatDay);
    preferences.remove(reminderKey('x', i).c_str());
    lastError = "";
    renderRemindersPage();
    return;
  }

  lastError = "Erinnerungsliste ist voll (max. 8).";
  renderRemindersPage();
}

void deleteSavedReminder(lv_event_t *event) {
  const uintptr_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  if (index >= maxReminders || reminders[index].title.isEmpty()) {
    return;
  }

  reminders[index] = {"", ReminderRepeat::Daily, 0, ""};
  preferences.remove(reminderKey('n', index).c_str());
  preferences.remove(reminderKey('f', index).c_str());
  preferences.remove(reminderKey('d', index).c_str());
  preferences.remove(reminderKey('x', index).c_str());
  lastError = "";
  renderRemindersPage();
}

void dismissDashboardReminder(lv_event_t *event) {
  const uintptr_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  const String today = currentLocalDate();
  if (index >= maxReminders || reminders[index].title.isEmpty() || today.isEmpty()) {
    return;
  }

  reminders[index].dismissedDate = today;
  preferences.putString(reminderKey('x', index).c_str(), today);
  refreshDashboard();
}

void showReminders() {
  renderRemindersPage();
}

void renderRemindersPage() {
  preparePage(0xF5F7FA, 0x000000);
  makeLabel(currentScreen, "Erinnerungen", 10, 10, 300, 30, 0x000000);
  makeLabel(currentScreen, "Gespeichert (X loescht)", 10, 34, 220, 22, 0x000000);

  lv_obj_t *list = lv_obj_create(currentScreen);
  styleLightSurface(list, static_cast<lv_opa_t>(200));
  calendarEventsPane = list;
  lv_obj_set_pos(list, 10, 58);
  lv_obj_set_size(list, 220, 252);
  lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
  lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(list, 5, LV_PART_MAIN);
  bool hasReminders = false;
  for (uint8_t i = 0; i < maxReminders; ++i) {
    if (reminders[i].title.isEmpty()) {
      continue;
    }

    hasReminders = true;
    lv_obj_t *row = lv_obj_create(list);
    styleLightSurface(row, static_cast<lv_opa_t>(200));
    lv_obj_set_size(row, 195, 54);
    makeLabel(row, reminders[i].title + "\n" + reminderRepeatLabel(reminders[i]),
              4, 3, 140, 48);
    makeButton(row, "X", 148, 6, 40, 40, deleteSavedReminder,
               reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
  }
  if (!hasReminders) {
    makeLabel(list, "Noch keine Erinnerungen.", 8, 8, 195, 32);
  }

  reminderTitleArea = lv_textarea_create(currentScreen);
  styleTextInput(reminderTitleArea);
  lv_textarea_set_placeholder_text(reminderTitleArea, "Erinnerungstext");
  lv_textarea_set_one_line(reminderTitleArea, true);
  lv_obj_set_pos(reminderTitleArea, 245, 48);
  lv_obj_set_size(reminderTitleArea, 225, 36);
  lv_obj_add_event_cb(reminderTitleArea, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(reminderTitleArea, focusKeyboardCallback, LV_EVENT_ALL, nullptr);

  reminderRepeatDropdown = lv_dropdown_create(currentScreen);
  styleTextInput(reminderRepeatDropdown);
  lv_dropdown_set_options(reminderRepeatDropdown,
                          "Taeglich\nWoechentlich\nMonatlich");
  lv_obj_set_pos(reminderRepeatDropdown, 245, 91);
  lv_obj_set_size(reminderRepeatDropdown, 225, 36);
  lv_obj_add_event_cb(reminderRepeatDropdown, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(reminderRepeatDropdown, reminderRepeatChanged,
                      LV_EVENT_VALUE_CHANGED, nullptr);

  reminderWeekdayDropdown = lv_dropdown_create(currentScreen);
  styleTextInput(reminderWeekdayDropdown);
  lv_dropdown_set_options(reminderWeekdayDropdown,
                          "Sonntag\nMontag\nDienstag\nMittwoch\nDonnerstag\nFreitag\nSamstag");
  int weekday = 0;
  int dayOfMonth = 1;
  int daysInMonth = 31;
  if (currentLocalCalendarFields(weekday, dayOfMonth, daysInMonth)) {
    lv_dropdown_set_selected(reminderWeekdayDropdown,
                             static_cast<uint16_t>(weekday));
  }
  lv_obj_set_pos(reminderWeekdayDropdown, 245, 134);
  lv_obj_set_size(reminderWeekdayDropdown, 225, 36);
  lv_obj_add_flag(reminderWeekdayDropdown, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_event_cb(reminderWeekdayDropdown, activityCallback, LV_EVENT_PRESSED,
                      nullptr);

  reminderMonthdayArea = lv_textarea_create(currentScreen);
  styleTextInput(reminderMonthdayArea);
  lv_textarea_set_placeholder_text(reminderMonthdayArea, "Monatstag 1-31");
  lv_textarea_set_accepted_chars(reminderMonthdayArea, "0123456789");
  lv_textarea_set_max_length(reminderMonthdayArea, 2);
  lv_textarea_set_one_line(reminderMonthdayArea, true);
  const String today = currentLocalDate();
  lv_textarea_set_text(reminderMonthdayArea,
                       today.isEmpty() ? "1" : today.substring(8, 10).c_str());
  lv_obj_set_pos(reminderMonthdayArea, 245, 134);
  lv_obj_set_size(reminderMonthdayArea, 225, 36);
  lv_obj_add_flag(reminderMonthdayArea, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_event_cb(reminderMonthdayArea, activityCallback, LV_EVENT_PRESSED,
                      nullptr);
  lv_obj_add_event_cb(reminderMonthdayArea, focusKeyboardCallback, LV_EVENT_ALL,
                      nullptr);

  createKeyboard(reminderTitleArea);
  makeButton(currentScreen, "Speichern", 245, 183, 225, 42, addReminder);
  makeButton(currentScreen, "Zurueck", 245, 232, 225, 42, backToDashboard);
  if (!lastError.isEmpty()) {
    statusLabel = makeLabel(currentScreen, lastError, 245, 278, 225, 36, 0x000000);
  }
}

void addAppointment(lv_event_t *) {
  const String title = lv_textarea_get_text(titleArea);
  const String date = lv_textarea_get_text(dateArea);
  const String time = lv_textarea_get_text(timeArea);
  if (title.isEmpty() || !validDate(date) || !validTime(time)) {
    lastError = "Titel, Datum (JJJJ-MM-TT) und Uhrzeit (HH:MM) pruefen.";
    showCalendar();
    statusLabel = makeLabel(currentScreen, lastError, 245, 266, 225, 42, 0x000000);
    return;
  }

  for (uint8_t i = 0; i < maxAppointments; ++i) {
    if (appointments[i].title.isEmpty()) {
      appointments[i] = {date, time, title};
      preferences.putString(appointmentKey('d', i).c_str(), date);
      preferences.putString(appointmentKey('t', i).c_str(), time);
      preferences.putString(appointmentKey('n', i).c_str(), title);
      lastError = "";
      showCalendar();
      return;
    }
  }

  lastError = "Kalender ist voll (max. 12 Termine).";
  showCalendar();
}

void deleteAppointment(lv_event_t *event) {
  const uintptr_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  if (index >= maxAppointments || appointments[index].title.isEmpty()) {
    return;
  }

  appointments[index] = {"", "", ""};
  preferences.remove(appointmentKey('d', index).c_str());
  preferences.remove(appointmentKey('t', index).c_str());
  preferences.remove(appointmentKey('n', index).c_str());
  lastError = "";
  showCalendar();
}

void showCalendar() {
  preparePage(0xF5F7FA, 0x000000);
  makeLabel(currentScreen, "Kalender", 10, 10, 300, 30, 0x000000);
  makeLabel(currentScreen, "Gespeichert (X loescht)", 10, 34, 220, 22, 0x000000);
  lv_obj_t *events = lv_obj_create(currentScreen);
  styleLightSurface(events, static_cast<lv_opa_t>(200));
  calendarEventsPane = events;
  lv_obj_set_pos(events, 10, 58);
  lv_obj_set_size(events, 220, 255);
  lv_obj_set_scrollbar_mode(events, LV_SCROLLBAR_MODE_AUTO);
  lv_obj_set_flex_flow(events, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(events, 5, LV_PART_MAIN);
  bool hasAppointments = false;
  for (uint8_t i = 0; i < maxAppointments; ++i) {
    if (appointments[i].title.isEmpty()) {
      continue;
    }

    hasAppointments = true;
    lv_obj_t *row = lv_obj_create(events);
    styleLightSurface(row, static_cast<lv_opa_t>(200));
    lv_obj_set_size(row, 195, 52);
    makeLabel(row, appointments[i].date + " " + appointments[i].time + "\n" +
                       appointments[i].title,
              4, 3, 140, 46);
    makeButton(row, "X", 148, 5, 40, 40, deleteAppointment,
               reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
  }
  if (!hasAppointments) {
    makeLabel(events, "Noch keine Termine.", 8, 8, 190, 30);
  }

  titleArea = lv_textarea_create(currentScreen);
  styleTextInput(titleArea);
  lv_textarea_set_placeholder_text(titleArea, "Termin");
  lv_obj_set_pos(titleArea, 245, 48);
  lv_obj_set_size(titleArea, 225, 34);

  dateArea = lv_textarea_create(currentScreen);
  styleTextInput(dateArea);
  lv_textarea_set_placeholder_text(dateArea, "Datum JJJJ-MM-TT");
  const String today = currentLocalDate();
  if (!today.isEmpty()) {
    lv_textarea_set_text(dateArea, today.c_str());
  }
  lv_obj_set_pos(dateArea, 245, 88);
  lv_obj_set_size(dateArea, 225, 34);

  timeArea = lv_textarea_create(currentScreen);
  styleTextInput(timeArea);
  lv_textarea_set_placeholder_text(timeArea, "Uhrzeit HH:MM");
  lv_textarea_set_text(timeArea, "09:00");
  lv_obj_set_pos(timeArea, 245, 128);
  lv_obj_set_size(timeArea, 225, 34);

  for (lv_obj_t *area : {titleArea, dateArea, timeArea}) {
    lv_textarea_set_one_line(area, true);
    lv_obj_add_event_cb(area, activityCallback, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(area, focusKeyboardCallback, LV_EVENT_ALL, nullptr);
  }

  createKeyboard(titleArea);
  makeButton(currentScreen, "Termin speichern", 245, 174, 225, 40, addAppointment);
  makeButton(currentScreen, "Zurueck", 245, 222, 225, 40, backToDashboard);
  if (!lastError.isEmpty()) {
    statusLabel = makeLabel(currentScreen, lastError, 245, 266, 225, 42, 0x000000);
  }
}

void startWifiConnectionIfSaved() {
  const String ssid = preferences.getString("wifiSsid", "");
  const String password = preferences.getString("wifiPassword", "");
  if (!ssid.isEmpty()) {
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
    WiFi.begin(ssid.c_str(), password.c_str());
    connectingToWifi = true;
    wifiConnectStartedMs = millis();
  }
}

void updateWifiConnection() {
  if (!connectingToWifi) {
    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    connectingToWifi = false;
    weatherBlockedOnCurrentWifi = false;
    configTzTime("UTC0", "pool.ntp.org", "time.cloudflare.com");
    lastError = "";
    lastWeatherFetchMs = 0;
    weatherFetchFailed = false;
    if (statusLabel != nullptr && lv_obj_is_valid(statusLabel)) {
      lv_label_set_text(statusLabel, "Verbunden. Uhrzeit und Wetter werden geladen.");
    }
    return;
  }

  if (millis() - wifiConnectStartedMs > 20000) {
    WiFi.disconnect(false, false);
    connectingToWifi = false;
    lastError = "WLAN-Verbindung fehlgeschlagen. Passwort oder Empfang pruefen.";
    Serial.println("[WIFI] Verbindungsversuch gestoppt; erneuter Versuch manuell.");
    if (statusLabel != nullptr && lv_obj_is_valid(statusLabel)) {
      lv_label_set_text(statusLabel, lastError.c_str());
    }
  }
}

void loadSavedSettings() {
  weatherLocation = preferences.getString("location", "");
  weatherLocationQuery = preferences.getString("locationQuery", "");
  weatherLatitude = preferences.getFloat("latitude", 0);
  weatherLongitude = preferences.getFloat("longitude", 0);
  hasWeatherLocation = preferences.getBool("hasLocation", false);
  weatherUtcOffsetSeconds = preferences.getInt("utcOffset", 3600);
  const float savedTemperature = preferences.getFloat("temperature", NAN);
  const int savedCode = preferences.getInt("weatherCode", -1);
  if (!isnan(savedTemperature) && savedCode >= 0) {
    currentTemperature = savedTemperature;
    currentWeatherCode = savedCode;
    weatherSummary = String(currentTemperature, 1) + " C, " +
                     weatherDescription(currentWeatherCode);
  }
  loadAppointments();
  loadReminders();
}

}  // namespace

void setup() {
  pinMode(backlightPin, OUTPUT);
  digitalWrite(backlightPin, HIGH);
  Serial.begin(115200);
  delay(500);
  Serial.println("[BOOT] touch-v10");
  preferences.begin("deskdisplay", false);
  loadSavedSettings();
  lv_init();
  displayBuffer = static_cast<lv_color_t *>(heap_caps_malloc(
      sizeof(lv_color_t) * displayWidth * lvglBufferRows,
      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  if (displayBuffer == nullptr) {
    Serial.println("Fehler: LVGL-Displaypuffer konnte nicht reserviert werden.");
    while (true) {
      delay(1000);
    }
  }
  tft.init();
  tft.setRotation(1);
  tft.setTouch(touchCalibration);
  lv_display_t *display = lv_display_create(displayWidth, displayHeight);
  lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
  lv_display_set_flush_cb(display, flushDisplay);
  lv_display_set_buffers(display, displayBuffer, nullptr,
                         sizeof(lv_color_t) * displayWidth * lvglBufferRows,
                         LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_indev_t *touch = lv_indev_create();
  lv_indev_set_type(touch, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(touch, readTouch);
  ledcSetup(backlightChannel, 5000, 8);
  ledcAttachPin(backlightPin, backlightChannel);
  setBacklight(0.8f);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  startWifiConnectionIfSaved();
  showDashboard();
  Serial.println("Desk display gestartet.");
}

void loop() {
  static uint32_t previousTick = millis();
  const uint32_t now = millis();
  lv_tick_inc(now - previousTick);
  previousTick = now;
  lv_timer_handler();
  processLocationSuggestionDebounce();

  updateWifiConnection();

  if (now - lastUiRefreshMs >= 1000) {
    refreshDashboard();
    lastUiRefreshMs = now;
  }

  const uint32_t weatherInterval =
      weatherFetchFailed ? weatherRetryMs : weatherRefreshMs;
  if (WiFi.status() == WL_CONNECTED && !weatherBlockedOnCurrentWifi &&
      time(nullptr) >= 1700000000 &&
      (lastWeatherFetchMs == 0 ||
       now - lastWeatherFetchMs >= weatherInterval)) {
    String networkError;
    if (hasUsableWifiForHttp(networkError)) {
      updateWeather();
    } else {
      lastError = networkError;
      weatherSummary = lastError;
      lastWeatherFetchMs = millis();
      weatherFetchFailed = true;
    }
    refreshDashboard();
  }

  delay(5);
}
