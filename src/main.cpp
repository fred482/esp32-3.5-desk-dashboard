#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp32_smartdisplay.h>
#include <time.h>

#include "background_image.h"
#include "open_meteo_ca.h"

namespace {

constexpr uint32_t screensaverDelayMs = 30000;
constexpr uint32_t weatherRefreshMs = 30UL * 60UL * 1000UL;
constexpr uint32_t dashboardTextColor = 0x101010;
constexpr char reminderStartTime[] = "04:00";
constexpr uint8_t maxAppointments = 12;
constexpr uint8_t maxReminders = 8;
constexpr uint8_t maxDashboardReminders = 2;
constexpr uint8_t maxWifiNetworks = 16;
constexpr uint32_t bleScanSeconds = 5;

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

Preferences preferences;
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
uint32_t lastActivityMs = 0;
uint32_t lastUiRefreshMs = 0;
uint32_t wifiConnectStartedMs = 0;
bool hasWeatherLocation = false;
bool connectingToWifi = false;
bool screenSaverActive = false;
bool wakeRequested = false;

lv_obj_t *currentScreen = nullptr;
lv_obj_t *clockLabel = nullptr;
lv_obj_t *dateLabel = nullptr;
lv_obj_t *weatherLabel = nullptr;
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
String reminderPanelSignature;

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

bool httpsGet(const String &url, String &body, String &error) {
  if (time(nullptr) < 1700000000) {
    error = "Uhrzeit wird noch synchronisiert; bitte gleich erneut versuchen.";
    return false;
  }

  WiFiClientSecure secureClient;
  secureClient.setCACert(openMeteoRootCa);
  secureClient.setHandshakeTimeout(10);

  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(secureClient, url)) {
    error = "HTTPS-Verbindung konnte nicht gestartet werden.";
    return false;
  }

  const int responseCode = http.GET();
  if (responseCode != HTTP_CODE_OK) {
    error = "Wetterdienst antwortet mit HTTP " + String(responseCode) + ".";
    http.end();
    return false;
  }

  body = http.getString();
  http.end();
  return true;
}

bool updateWeather() {
  if (WiFi.status() != WL_CONNECTED) {
    lastError = "Wetter: keine WLAN-Verbindung.";
    weatherSummary = lastError;
    return false;
  }

  if (!hasWeatherLocation) {
    lastError = "Bitte zuerst einen Wetterort einstellen.";
    weatherSummary = lastError;
    return false;
  }

  String url = "https://api.open-meteo.com/v1/forecast?latitude=";
  url += String(weatherLatitude, 5);
  url += "&longitude=" + String(weatherLongitude, 5);
  url += "&current=temperature_2m,weather_code&timezone=auto";

  String body;
  String error;
  if (!httpsGet(url, body, error)) {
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
  lastWeatherFetchMs = millis();
  return true;
}

bool resolveWeatherLocation(const String &place) {
  if (WiFi.status() != WL_CONNECTED) {
    lastError = "Zum Suchen des Orts muss WLAN verbunden sein.";
    return false;
  }

  String body;
  String error;
  const String url =
      "https://geocoding-api.open-meteo.com/v1/search?name=" +
      urlEncode(place) + "&count=1&language=de&format=json";
  if (!httpsGet(url, body, error)) {
    lastError = error;
    return false;
  }

  JsonDocument document;
  const DeserializationError parseError = deserializeJson(document, body);
  if (parseError) {
    lastError = "Ortssuche ungueltig: " + String(parseError.c_str());
    return false;
  }

  JsonArray results = document["results"].as<JsonArray>();
  if (results.isNull() || results.size() == 0) {
    lastError = "Kein passender Ort gefunden.";
    return false;
  }

  JsonObject location = results[0];
  if (location["latitude"].isNull() || location["longitude"].isNull()) {
    lastError = "Der Ort hat keine Koordinaten.";
    return false;
  }

  weatherLatitude = location["latitude"].as<float>();
  weatherLongitude = location["longitude"].as<float>();
  weatherLocationQuery = place;
  weatherLocation = location["name"] | place;
  const char *admin = location["admin1"] | "";
  if (admin[0] != '\0' && weatherLocation != admin) {
    weatherLocation += ", ";
    weatherLocation += admin;
  }

  hasWeatherLocation = true;
  preferences.putString("location", weatherLocation);
  preferences.putString("locationQuery", weatherLocationQuery);
  preferences.putFloat("latitude", weatherLatitude);
  preferences.putFloat("longitude", weatherLongitude);
  preferences.putBool("hasLocation", true);
  return updateWeather();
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
void dismissScreenSaverReminder(lv_event_t *event);
void activityCallback(lv_event_t *event);

void refreshDashboard() {
  if (clockLabel != nullptr && lv_obj_is_valid(clockLabel)) {
    lv_label_set_text(clockLabel, currentLocalTime().c_str());
  }
  if (dateLabel != nullptr && lv_obj_is_valid(dateLabel)) {
    lv_label_set_text(dateLabel, currentLocalDateLabel().c_str());
  }
  if (weatherLabel != nullptr && lv_obj_is_valid(weatherLabel)) {
    String text = weatherLocation.isEmpty() ? "Wetterort nicht eingestellt"
                                            : weatherLocation + "\n" + weatherSummary;
    lv_label_set_text(weatherLabel, text.c_str());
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
          const uint8_t displayLimit =
              screenSaverActive ? 5 : maxDashboardReminders;
          if (displayed >= displayLimit) {
            continue;
          }

          lv_obj_t *row = lv_obj_create(reminderPanel);
          lv_obj_set_pos(row, 0, displayed * 34);
          lv_obj_set_size(row, screenSaverActive ? 220 : 215, 32);
          lv_obj_set_style_pad_all(row, 1, LV_PART_MAIN);
          if (screenSaverActive) {
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_bg_color(row, lv_color_white(), LV_PART_MAIN);
            lv_obj_set_style_radius(row, 6, LV_PART_MAIN);
            lv_obj_add_event_cb(row, activityCallback, LV_EVENT_PRESSED, nullptr);
            lv_obj_add_event_cb(
                row, dismissScreenSaverReminder, LV_EVENT_CLICKED,
                reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            lv_obj_t *label = lv_label_create(row);
            lv_label_set_text(label, reminders[i].title.c_str());
            lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
            lv_obj_set_pos(label, 6, 2);
            lv_obj_set_size(label, 208, 28);
            lv_obj_set_style_text_color(label, lv_color_hex(dashboardTextColor),
                                        LV_PART_MAIN);
          } else {
            makeLabel(row, reminders[i].title, 2, 1, 174, 28,
                      dashboardTextColor);
            makeButton(row, "X", 180, 0, 32, 30, dismissDashboardReminder,
                       reinterpret_cast<void *>(static_cast<uintptr_t>(i)),
                       0xFFFFFF, dashboardTextColor, LV_OPA_70);
          }
          ++displayed;
        }
      }
      if (dueCount == 0) {
        makeLabel(reminderPanel, "Keine faelligen Erinnerungen", 4, 4, 215, 30,
                  dashboardTextColor);
      } else if (!screenSaverActive && dueCount > maxDashboardReminders) {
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
    lastActivityMs = millis();
    if (screenSaverActive) {
      wakeRequested = true;
    }
  }
}

void preparePage(uint32_t background = 0x101827,
                 uint32_t textColor = 0xF5F7FA,
                 bool useBackgroundImage = false) {
  currentScreen = lv_scr_act();
  lv_obj_clean(currentScreen);
  lv_obj_add_event_cb(currentScreen, activityCallback, LV_EVENT_PRESSED, nullptr);
  smartdisplay_lcd_set_backlight(0.8f);
  lv_obj_set_style_bg_color(currentScreen, lv_color_hex(background), LV_PART_MAIN);
  if (useBackgroundImage) {
    lv_obj_set_style_bg_image_src(currentScreen, &backgroundImage, LV_PART_MAIN);
    lv_obj_set_style_bg_image_opa(currentScreen, LV_OPA_COVER, LV_PART_MAIN);
  }
  lv_obj_set_style_text_color(currentScreen, lv_color_hex(textColor), LV_PART_MAIN);
  lv_obj_set_style_text_font(currentScreen, &lv_font_montserrat_14, LV_PART_MAIN);
  clockLabel = nullptr;
  dateLabel = nullptr;
  weatherLabel = nullptr;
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
  reminderPanelSignature = "";
}

lv_obj_t *makeLabel(lv_obj_t *parent, const String &text, int x, int y,
                    int width = 300, int height = 28, uint32_t color = 0xF5F7FA) {
  lv_obj_t *label = lv_label_create(parent);
  lv_label_set_text(label, text.c_str());
  lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
  lv_obj_set_pos(label, x, y);
  lv_obj_set_size(label, width, height);
  lv_obj_set_style_text_color(label, lv_color_hex(color), LV_PART_MAIN);
  lv_obj_add_flag(label, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(label, LV_OBJ_FLAG_EVENT_BUBBLE);
  lv_obj_add_event_cb(label, activityCallback, LV_EVENT_PRESSED, nullptr);
  return label;
}

lv_obj_t *makeContrastPanel(lv_obj_t *parent, int x, int y, int width, int height) {
  lv_obj_t *panel = lv_obj_create(parent);
  lv_obj_set_pos(panel, x, y);
  lv_obj_set_size(panel, width, height);
  lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(panel, lv_color_white(), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(panel, LV_OPA_70, LV_PART_MAIN);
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
  lv_obj_set_pos(button, x, y);
  lv_obj_set_size(button, width, height);
  lv_obj_set_style_bg_color(button, lv_color_hex(backgroundColor), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(button, backgroundOpacity, LV_PART_MAIN);
  lv_obj_add_event_cb(button, activityCallback, LV_EVENT_PRESSED, nullptr);
  if (callback != nullptr) {
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, userData);
  }

  lv_obj_t *label = lv_label_create(button);
  lv_label_set_text(label, text.c_str());
  lv_obj_set_style_text_color(label, lv_color_hex(textColor), LV_PART_MAIN);
  lv_obj_center(label);
  return button;
}

void showDashboard();
void showSettings();
void showCalendar();
void showReminders();
void showWifiNetworks();
void showBluetoothDevices();
void showWeatherLocationForm();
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

void showDashboard() {
  screenSaverActive = false;
  wakeRequested = false;
  lastActivityMs = millis();
  preparePage(0x101827, dashboardTextColor, true);

  clockLabel = makeLabel(currentScreen, "--:--", 12, 8, 210, 66,
                         dashboardTextColor);
  lv_obj_set_style_text_font(clockLabel, &lv_font_montserrat_40, LV_PART_MAIN);
  dateLabel = makeLabel(currentScreen, "Datum wird geladen", 230, 20, 240, 38,
                        dashboardTextColor);
  lv_obj_set_style_text_font(dateLabel, &lv_font_montserrat_18, LV_PART_MAIN);
  weatherLabel = makeLabel(currentScreen, weatherSummary, 12, 86, 210, 78,
                           dashboardTextColor);
  makeContrastPanel(currentScreen, 238, 64, 234, 190);
  makeLabel(currentScreen, "Erinnerungen", 245, 70, 220, 24,
            dashboardTextColor);
  reminderPanel = lv_obj_create(currentScreen);
  lv_obj_set_pos(reminderPanel, 245, 96);
  lv_obj_set_size(reminderPanel, 225, 76);
  lv_obj_set_style_pad_all(reminderPanel, 2, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(reminderPanel, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(reminderPanel, 0, LV_PART_MAIN);
  makeLabel(currentScreen, "Heutige Termine", 245, 176, 220, 22,
            dashboardTextColor);
  agendaLabel = makeLabel(currentScreen, "", 245, 200, 220, 52,
                          dashboardTextColor);
  makeButton(currentScreen, "Einstellungen", 10, 258, 145, 50,
              settingsButtonCallback, nullptr, 0xFFFFFF, dashboardTextColor,
              LV_OPA_70);
  makeButton(currentScreen, "Kalender", 165, 258, 145, 50,
              calendarButtonCallback, nullptr, 0xFFFFFF, dashboardTextColor,
              LV_OPA_70);
  makeButton(currentScreen, "Erinnerungen", 320, 258, 150, 50,
             [](lv_event_t *) { showReminders(); }, nullptr, 0xFFFFFF,
             dashboardTextColor, LV_OPA_70);
  refreshDashboard();
}

void showScreenSaver() {
  screenSaverActive = true;
  wakeRequested = false;
  preparePage(0x030712, dashboardTextColor, true);
  smartdisplay_lcd_set_backlight(0.18f);
  clockLabel = makeLabel(currentScreen, "--:--", 12, 8, 210, 66,
                         dashboardTextColor);
  lv_obj_set_style_text_font(clockLabel, &lv_font_montserrat_40, LV_PART_MAIN);
  dateLabel = makeLabel(currentScreen, "Datum wird geladen", 230, 20, 240, 38,
                        dashboardTextColor);
  lv_obj_set_style_text_font(dateLabel, &lv_font_montserrat_18, LV_PART_MAIN);
  weatherLabel = makeLabel(currentScreen, weatherSummary, 12, 86, 210, 78,
                           dashboardTextColor);
  makeContrastPanel(currentScreen, 238, 64, 234, 207);
  makeLabel(currentScreen, "Erinnerungen", 245, 70, 220, 24,
            dashboardTextColor);
  reminderPanel = lv_obj_create(currentScreen);
  lv_obj_set_pos(reminderPanel, 245, 96);
  lv_obj_set_size(reminderPanel, 220, 172);
  lv_obj_set_style_pad_all(reminderPanel, 2, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(reminderPanel, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_border_width(reminderPanel, 0, LV_PART_MAIN);
  makeContrastPanel(currentScreen, 8, 274, 220, 38);
  makeLabel(currentScreen, "Antippen zum Erledigen", 12, 278, 210, 25,
            dashboardTextColor);
  refreshDashboard();
}

void connectToWifi(const String &ssid, const String &password) {
  selectedSsid = ssid;
  preferences.putString("wifiSsid", ssid);
  preferences.putString("wifiPassword", password);
  WiFi.mode(WIFI_STA);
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
  lv_textarea_set_password_mode(passwordArea, true);
  lv_textarea_set_placeholder_text(passwordArea, "Passwort");
  lv_obj_set_pos(passwordArea, 10, 82);
  lv_obj_set_size(passwordArea, 300, 40);
  lv_obj_add_event_cb(passwordArea, activityCallback, LV_EVENT_PRESSED, nullptr);
  keyboard = lv_keyboard_create(currentScreen);
  lv_obj_add_event_cb(keyboard, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_set_pos(keyboard, 10, 135);
  lv_obj_set_size(keyboard, 460, 180);
  lv_obj_add_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
  lv_keyboard_set_textarea(keyboard, passwordArea);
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
      lv_obj_set_size(button, 430, 42);
      lv_obj_add_event_cb(button, activityCallback, LV_EVENT_PRESSED, nullptr);
      lv_obj_add_event_cb(button, wifiNetworkCallback, LV_EVENT_CLICKED,
                          reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
      lv_obj_t *label = lv_label_create(button);
      lv_label_set_text(label, wifiLabels[i].c_str());
      lv_obj_center(label);
    }
  }
}

void showBluetoothDevices() {
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  NimBLEScanResults results = scan->start(bleScanSeconds, false);

  String devices;
  for (int i = 0; i < results.getCount(); ++i) {
    NimBLEAdvertisedDevice device = results.getDevice(i);
    const String name = device.haveName() ? String(device.getName().c_str())
                                          : "(ohne Namen)";
    devices += name + "\n" + String(device.getAddress().toString().c_str()) +
               "  " + String(device.getRSSI()) + " dBm\n\n";
  }
  scan->clearResults();

  preparePage();
  makeLabel(currentScreen, "Bluetooth-LE in der Naehe", 10, 12, 300, 34, 0xFBBF24);
  makeButton(currentScreen, "Zurueck", 330, 8, 140, 38, settingsButtonCallback);
  lv_obj_t *list = lv_obj_create(currentScreen);
  lv_obj_set_pos(list, 10, 55);
  lv_obj_set_size(list, 460, 255);
  lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
  makeLabel(list, devices.isEmpty() ? "Keine BLE-Geraete gefunden." : devices,
            8, 8, 430, 230);
}

void showSettings() {
  screenSaverActive = false;
  lastActivityMs = millis();
  preparePage();
  makeLabel(currentScreen, "Einstellungen", 10, 15, 300, 32, 0xFBBF24);
  makeLabel(currentScreen, "Wetterort: " +
            (weatherLocation.isEmpty() ? String("nicht eingestellt") : weatherLocation),
            10, 55, 460, 40);
  makeButton(currentScreen, "WLAN suchen", 10, 105, 220, 48,
             [](lv_event_t *) { showWifiNetworks(); });
  makeButton(currentScreen, "Bluetooth suchen", 245, 105, 225, 48,
             [](lv_event_t *) { showBluetoothDevices(); });
  makeButton(currentScreen, "Wetterort aendern", 10, 165, 220, 48,
             [](lv_event_t *) { showWeatherLocationForm(); });
  makeButton(currentScreen, "Kalender", 245, 165, 225, 48,
             calendarButtonCallback);
  makeButton(currentScreen, "Zurueck", 10, 225, 220, 48,
             backToDashboard);
  if (!lastError.isEmpty()) {
    statusLabel = makeLabel(currentScreen, lastError, 245, 225, 225, 60, 0xFCA5A5);
  } else if (WiFi.status() == WL_CONNECTED) {
    makeLabel(currentScreen, "WLAN verbunden: " + WiFi.SSID(), 245, 225, 225, 60, 0x86EFAC);
  } else {
    makeLabel(currentScreen, "WLAN nicht verbunden", 245, 225, 225, 30, 0xFCA5A5);
  }
}

void showWeatherLocationForm() {
  preparePage();
  makeLabel(currentScreen, "Wetterort eingeben", 10, 18, 300, 30, 0xFBBF24);
  makeLabel(currentScreen, "Stadt oder Postleitzahl", 10, 49, 300, 25);
  locationArea = lv_textarea_create(currentScreen);
  lv_textarea_set_placeholder_text(locationArea, "z.B. Zuerich");
  if (!weatherLocationQuery.isEmpty()) {
    lv_textarea_set_text(locationArea, weatherLocationQuery.c_str());
  } else if (!weatherLocation.isEmpty()) {
    lv_textarea_set_text(locationArea, weatherLocation.c_str());
  }
  lv_obj_set_pos(locationArea, 10, 80);
  lv_obj_set_size(locationArea, 295, 42);
  lv_obj_add_event_cb(locationArea, activityCallback, LV_EVENT_PRESSED, nullptr);
  keyboard = lv_keyboard_create(currentScreen);
  lv_obj_add_event_cb(keyboard, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_set_pos(keyboard, 10, 140);
  lv_obj_set_size(keyboard, 460, 170);
  lv_obj_add_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
  lv_keyboard_set_textarea(keyboard, locationArea);
  lv_obj_add_event_cb(locationArea, [](lv_event_t *event) {
    if (lv_event_get_code(event) == LV_EVENT_FOCUSED && keyboard != nullptr) {
      lv_obj_remove_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
      lv_keyboard_set_textarea(keyboard,
                               static_cast<lv_obj_t *>(lv_event_get_target(event)));
    }
  }, LV_EVENT_ALL, nullptr);
  makeButton(currentScreen, "Speichern", 320, 52, 145, 40, [](lv_event_t *) {
    const String place = lv_textarea_get_text(locationArea);
    if (place.isEmpty()) {
      lastError = "Bitte einen Ort eingeben.";
      showWeatherLocationForm();
      return;
    }

    if (resolveWeatherLocation(place)) {
      showSettings();
    } else {
      showWeatherLocationForm();
      statusLabel = makeLabel(currentScreen, lastError, 320, 105, 145, 34, 0xFCA5A5);
    }
  });
  makeButton(currentScreen, "Abbrechen", 320, 100, 145, 40, settingsButtonCallback);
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
      showReminders();
      return;
    }
    repeatDay = static_cast<uint8_t>(day.toInt());
  }

  if (title.isEmpty()) {
    lastError = "Bitte einen Erinnerungstext eingeben.";
    showReminders();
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
    showReminders();
    return;
  }

  lastError = "Erinnerungsliste ist voll (max. 8).";
  showReminders();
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
  showReminders();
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

void dismissScreenSaverReminder(lv_event_t *event) {
  const uintptr_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
  const String today = currentLocalDate();
  if (index >= maxReminders || reminders[index].title.isEmpty() || today.isEmpty()) {
    return;
  }

  reminders[index].dismissedDate = today;
  preferences.putString(reminderKey('x', index).c_str(), today);
  wakeRequested = false;
  lastActivityMs = millis();
  refreshDashboard();
}

void showReminders() {
  screenSaverActive = false;
  lastActivityMs = millis();
  preparePage();
  makeLabel(currentScreen, "Erinnerungen", 10, 10, 300, 30, 0xFBBF24);
  makeLabel(currentScreen, "Gespeichert (X loescht)", 10, 34, 220, 22, 0x94A3B8);

  lv_obj_t *list = lv_obj_create(currentScreen);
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
  lv_textarea_set_placeholder_text(reminderTitleArea, "Erinnerungstext");
  lv_textarea_set_one_line(reminderTitleArea, true);
  lv_obj_set_pos(reminderTitleArea, 245, 48);
  lv_obj_set_size(reminderTitleArea, 225, 36);
  lv_obj_add_event_cb(reminderTitleArea, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(reminderTitleArea, focusKeyboardCallback, LV_EVENT_ALL, nullptr);

  reminderRepeatDropdown = lv_dropdown_create(currentScreen);
  lv_dropdown_set_options(reminderRepeatDropdown,
                          "Taeglich\nWoechentlich\nMonatlich");
  lv_obj_set_pos(reminderRepeatDropdown, 245, 91);
  lv_obj_set_size(reminderRepeatDropdown, 225, 36);
  lv_obj_add_event_cb(reminderRepeatDropdown, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(reminderRepeatDropdown, reminderRepeatChanged,
                      LV_EVENT_VALUE_CHANGED, nullptr);

  reminderWeekdayDropdown = lv_dropdown_create(currentScreen);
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

  keyboard = lv_keyboard_create(currentScreen);
  lv_obj_add_event_cb(keyboard, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_set_pos(keyboard, 10, 48);
  lv_obj_set_size(keyboard, 220, 255);
  lv_obj_add_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
  lv_keyboard_set_textarea(keyboard, reminderTitleArea);
  makeButton(currentScreen, "Speichern", 245, 183, 225, 42, addReminder);
  makeButton(currentScreen, "Zurueck", 245, 232, 225, 42, backToDashboard);
  if (!lastError.isEmpty()) {
    statusLabel = makeLabel(currentScreen, lastError, 245, 278, 225, 36, 0xFCA5A5);
  }
}

void addAppointment(lv_event_t *) {
  const String title = lv_textarea_get_text(titleArea);
  const String date = lv_textarea_get_text(dateArea);
  const String time = lv_textarea_get_text(timeArea);
  if (title.isEmpty() || !validDate(date) || !validTime(time)) {
    lastError = "Titel, Datum (JJJJ-MM-TT) und Uhrzeit (HH:MM) pruefen.";
    showCalendar();
    statusLabel = makeLabel(currentScreen, lastError, 245, 266, 225, 42, 0xFCA5A5);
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
  screenSaverActive = false;
  lastActivityMs = millis();
  preparePage();
  makeLabel(currentScreen, "Kalender", 10, 10, 300, 30, 0xFBBF24);
  makeLabel(currentScreen, "Gespeichert (X loescht)", 10, 34, 220, 22, 0x94A3B8);
  lv_obj_t *events = lv_obj_create(currentScreen);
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
  lv_textarea_set_placeholder_text(titleArea, "Termin");
  lv_obj_set_pos(titleArea, 245, 48);
  lv_obj_set_size(titleArea, 225, 34);

  dateArea = lv_textarea_create(currentScreen);
  lv_textarea_set_placeholder_text(dateArea, "Datum JJJJ-MM-TT");
  const String today = currentLocalDate();
  if (!today.isEmpty()) {
    lv_textarea_set_text(dateArea, today.c_str());
  }
  lv_obj_set_pos(dateArea, 245, 88);
  lv_obj_set_size(dateArea, 225, 34);

  timeArea = lv_textarea_create(currentScreen);
  lv_textarea_set_placeholder_text(timeArea, "Uhrzeit HH:MM");
  lv_textarea_set_text(timeArea, "09:00");
  lv_obj_set_pos(timeArea, 245, 128);
  lv_obj_set_size(timeArea, 225, 34);

  for (lv_obj_t *area : {titleArea, dateArea, timeArea}) {
    lv_textarea_set_one_line(area, true);
    lv_obj_add_event_cb(area, activityCallback, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(area, focusKeyboardCallback, LV_EVENT_ALL, nullptr);
  }

  keyboard = lv_keyboard_create(currentScreen);
  lv_obj_add_event_cb(keyboard, activityCallback, LV_EVENT_PRESSED, nullptr);
  lv_obj_set_pos(keyboard, 10, 48);
  lv_obj_set_size(keyboard, 220, 255);
  lv_obj_add_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
  lv_keyboard_set_textarea(keyboard, titleArea);
  makeButton(currentScreen, "Termin speichern", 245, 174, 225, 40, addAppointment);
  makeButton(currentScreen, "Zurueck", 245, 222, 225, 40, backToDashboard);
  if (!lastError.isEmpty()) {
    statusLabel = makeLabel(currentScreen, lastError, 245, 266, 225, 42, 0xFCA5A5);
  }
}

void startWifiConnectionIfSaved() {
  const String ssid = preferences.getString("wifiSsid", "");
  const String password = preferences.getString("wifiPassword", "");
  if (!ssid.isEmpty()) {
    WiFi.mode(WIFI_STA);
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
    configTzTime("UTC0", "pool.ntp.org", "time.cloudflare.com");
    lastError = "";
    lastWeatherFetchMs = 0;
    if (statusLabel != nullptr && lv_obj_is_valid(statusLabel)) {
      lv_label_set_text(statusLabel, "Verbunden. Uhrzeit und Wetter werden geladen.");
    }
    return;
  }

  if (millis() - wifiConnectStartedMs > 20000) {
    connectingToWifi = false;
    lastError = "WLAN-Verbindung fehlgeschlagen. Passwort oder Empfang pruefen.";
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
  Serial.begin(115200);
  delay(500);

  preferences.begin("deskdisplay", false);
  loadSavedSettings();
  smartdisplay_init();
  lv_display_set_rotation(lv_display_get_default(), LV_DISPLAY_ROTATION_90);
  NimBLEDevice::init("");
  WiFi.mode(WIFI_STA);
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

  updateWifiConnection();
  if (wakeRequested) {
    showDashboard();
  } else if (!screenSaverActive && now - lastActivityMs >= screensaverDelayMs) {
    showScreenSaver();
  }

  if (now - lastUiRefreshMs >= 1000) {
    refreshDashboard();
    lastUiRefreshMs = now;
  }

  if (WiFi.status() == WL_CONNECTED && time(nullptr) >= 1700000000 &&
      (lastWeatherFetchMs == 0 || now - lastWeatherFetchMs >= weatherRefreshMs)) {
    updateWeather();
    refreshDashboard();
    lastWeatherFetchMs = millis();
  }

  delay(5);
}
