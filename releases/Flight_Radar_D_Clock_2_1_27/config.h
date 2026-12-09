#pragma once

// ============================================================
// MAC-защита индивидуальных сборок
// 0 — обычная прошивка без привязки к плате.
// 1 — прошивка работает полноценно только на указанной ESP32-C3.
// Для каждой защищённой платы указывайте её Wi-Fi STA MAC.
// ============================================================
#ifndef FIRMWARE_MAC_PROTECTION
#define FIRMWARE_MAC_PROTECTION 0
#endif

#ifndef FIRMWARE_LICENSED_MAC
#define FIRMWARE_LICENSED_MAC ""
#endif

#if (FIRMWARE_MAC_PROTECTION != 0) && (FIRMWARE_MAC_PROTECTION != 1)
#error "FIRMWARE_MAC_PROTECTION must be 0 or 1"
#endif

constexpr bool firmwareLicenseMacHex(char c) {
  return (c >= '0' && c <= '9') ||
         (c >= 'A' && c <= 'F') ||
         (c >= 'a' && c <= 'f');
}

// C++11-compatible compile-time check. N includes the terminating null byte.
template <unsigned int N>
constexpr bool firmwareLicenseMacValid(const char (&mac)[N]) {
  return N == 18 &&
         firmwareLicenseMacHex(mac[0]) && firmwareLicenseMacHex(mac[1]) && mac[2] == ':' &&
         firmwareLicenseMacHex(mac[3]) && firmwareLicenseMacHex(mac[4]) && mac[5] == ':' &&
         firmwareLicenseMacHex(mac[6]) && firmwareLicenseMacHex(mac[7]) && mac[8] == ':' &&
         firmwareLicenseMacHex(mac[9]) && firmwareLicenseMacHex(mac[10]) && mac[11] == ':' &&
         firmwareLicenseMacHex(mac[12]) && firmwareLicenseMacHex(mac[13]) && mac[14] == ':' &&
         firmwareLicenseMacHex(mac[15]) && firmwareLicenseMacHex(mac[16]) && mac[17] == '\0';
}

#if FIRMWARE_MAC_PROTECTION == 1
static_assert(firmwareLicenseMacValid(FIRMWARE_LICENSED_MAC),
              "MAC protection is enabled, but FIRMWARE_LICENSED_MAC is empty or invalid");
#endif
// ============================================================
// Служебная информация о программе (в начале файла настроек)
// ============================================================
constexpr char SERVICE_AUTHOR_LINE[] = "Программу для радара придумал и разработал Дмитрий Юрьевич Вольперт. Коммерческое использование программы и её текста другим лицам запрещено.";
constexpr char SERVICE_RIGHTS_LINE[] = "Все права на программу принадлежат исключительно Дмитрию Юрьевичу Вольперту.";
constexpr char SERVICE_CHANGES_LINE[] = "Вносить любые изменения в прошивку без согласования запрещено.";
constexpr char SERVICE_CONTACT_URL[] = "https://t.me/dvynsk";
constexpr char SERVICE_CHANNEL_URL[] = "https://t.me/FLIGHT_RADAR_D_CLOCK";

// Проверка служебной информации: без неё прошивка не собирается.
constexpr bool serviceTextContains(const char* text, const char* part) {
  for (int i = 0; text[i] != '\0'; ++i) {
    int j = 0;
    while (part[j] != '\0' && text[i + j] == part[j]) ++j;
    if (part[j] == '\0') return true;
  }
  return false;
}
static_assert(serviceTextContains(SERVICE_AUTHOR_LINE, "Вольперт"), "Служебная информация изменена: автор должен быть указан");
static_assert(serviceTextContains(SERVICE_RIGHTS_LINE, "Вольперту"), "Служебная информация изменена: права должны быть указаны");
static_assert(serviceTextContains(SERVICE_CHANGES_LINE, "запрещено"), "Служебная информация изменена: запрет изменений должен быть указан");
static_assert(serviceTextContains(SERVICE_CONTACT_URL, "t.me/dvynsk"), "Служебная информация изменена: контакт должен быть указан");
static_assert(serviceTextContains(SERVICE_CHANNEL_URL, "t.me/FLIGHT_RADAR_D_CLOCK"), "Служебная информация изменена: канал должен быть указан");
// ============================================================
// Flight Radar-D & Clock — отдельный файл настроек
// Меняйте параметры здесь, не в Flight_Radar_D_Clock.ino
// Важно: размер приложения и схему разделов меняйте в Arduino IDE, не здесь.
// Для версии 1.1.00 рекомендуется Flash Size 4MB и Huge APP (3MB No OTA/1MB SPIFFS).
// Настройки устройства хранятся в Preferences/NVS, поэтому SPIFFS в работе конфигурации не используется.
// ============================================================

#include <Arduino.h>

// ---------- WI-FI ----------
// Значения по умолчанию. Если Wi-Fi уже сохранён через веб-страницу,
// используется сохранённый во flash. Пустой SSID — запуск точки доступа Radar.
const char* WIFI_SSID     = "";
const char* WIFI_PASSWORD = "";

// Пароль точки доступа. Если параметр не задан или оставлен пустым/короче 8 символов,
// прошивка использует встроенный пароль 11223344. Можно заменить на свой (минимум 8 символов).
#ifndef RADAR_AP_PASSWORD
#define RADAR_AP_PASSWORD "11223344"
#endif

// ---------- OPENSKY OAUTH ----------
// Можно оставить пустым и ввести на странице /sources.
const char* OPENSKY_CLIENT_ID = "";
const char* OPENSKY_CLIENT_SECRET = "";

static const char* TOKEN_URL =
  "https://auth.opensky-network.org/auth/realms/opensky-network/protocol/openid-connect/token";

static const char* STATES_URL =
  "https://opensky-network.org/api/states/all";

// ---------- Центр радара ----------
constexpr double CENTER_LAT = 55.9726;
constexpr double CENTER_LON = 37.4146;

// ---------- Экран ----------
constexpr int SCREEN_W = 240;
constexpr int SCREEN_H = 240;
constexpr int CX = 120;
constexpr int CY = 120;

// ---------- Выводы GC9A01 на ESP32-C3 Mini ----------
constexpr int TFT_SCLK = 4;
constexpr int TFT_MOSI = 3;
constexpr int TFT_MISO = -1;
constexpr int TFT_DC   = 10;
constexpr int TFT_CS   = 1;
constexpr int TFT_RST  = 0;

// Отдельное имя, чтобы не конфликтовать с BOOT_PIN в ESP32 Arduino Core.
constexpr int RADAR_BOOT_PIN = 9;

// ---------- Масштабы радара ----------
constexpr int RADAR_MAX_RANGE_KM = 926; // 500 NM (500 морских миль)
const int RADII_KM[] = {6, 10, 20, 50, 100, 200, 400, RADAR_MAX_RANGE_KM};
constexpr int RADII_COUNT = sizeof(RADII_KM) / sizeof(RADII_KM[0]);
constexpr int RADAR_DEFAULT_RADIUS_INDEX = 5;   // 200 км (RADII_KM[5])

// ---------- Интервалы ----------
constexpr unsigned long UPDATE_INTERVAL_MS = 10000;
constexpr unsigned long OPENSKY_INTERVAL_MS = 22000;  // по умолчанию; меняется в веб-интерфейсе (22 с ≈ 3927 запросов в сутки)
constexpr unsigned long TOKEN_REFRESH_MS = 240000;

// ---------- Дополнительные источники ----------
constexpr bool ADSB_FI_ENABLED = true;      // adsb.fi работает и без OpenSky
constexpr int ADSB_QUERY_MAX_KM = 463;        // adsb.fi: радиус одного запроса 250 NM
constexpr int ADSB_TILE_STEP_KM = 640;       // шаг сетки 3×3 для больших масштабов
constexpr unsigned long ADSB_INTERVAL_MS = 10000;        // один запрос
constexpr unsigned long ADSB_TILED_INTERVAL_MS = 20000;  // 9 запросов по 1,1 с
constexpr bool EDGE_MARKERS_ENABLED = true;  // красные точки на краю для самолётов за пределами масштаба
constexpr int EDGE_FETCH_MAX_KM = 400;       // adsb.fi запрашивается шире (2× масштаба) только до этого радиуса
constexpr double MAX_POSITION_AGE_S = 180.0;  // позиции старше этого не показываются (адсб.fi отдаёт позиции с задержкой 60–110 с)

// FR24 Standard API (локальный сервер): запросы не чаще одного раза в FR24_STANDARD_MIN_INTERVAL_MS.
// Значения в миллисекундах; меняются здесь и в веб-форме «Интервал опроса» (в секундах).
constexpr unsigned long FR24_STANDARD_MIN_INTERVAL_MS = 5000UL;
constexpr unsigned long FR24_STANDARD_DEFAULT_INTERVAL_MS = 10000UL;
constexpr unsigned long FR24_STANDARD_MAX_INTERVAL_MS = 3600000UL;
constexpr int FR24_STANDARD_MAX_NM = 500;          // FR24 Standard: не дальше 500 морских миль (926 км)
constexpr double FR24_WEB_MAX_RANGE_KM = 926.0;    // FR24 Live Feed: не дальше 500 морских миль (926 км) от центра

// ---------- Рисование ----------
constexpr int RADAR_R = 108; // увеличенный радиус радара на экране 240×240

// ---------- Карта под радаром ----------
// Границы стран, побережья, крупные реки и озёра (Natural Earth, public domain), тёмно-синим под сеткой.
// true — рисовать карту, false — только сетка. Данные: radar_map_data.h (весь мир).
constexpr bool RADAR_MAP_ENABLED = true;
constexpr int MAX_AIRCRAFT = 48;   // уменьшено с 100: два массива Aircraft занимают статическую память, а heap нужен для TLS
constexpr int MAX_LABELS = 12;   // подписи рисуются для ближайших бортов, прошедших фильтры
